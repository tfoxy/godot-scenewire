//! custom `ShaderMaterial`s as item-space programs.
//!
//! The core never sees GLSL. Its adapter transpiles each shader's code once per GRP1 hash
//! (`@godot-scene-web/effects`' `transpileGodotItemShader`), registers the module with the executor,
//! and hands the applier a [`ProgramEntry`] for the hash: the program id and what the code
//! declares (render modes, uniforms, samplers), or a typed refusal. The applier then draws every
//! item whose effective material names that shader with a [`Binding`]: the program plus its
//! uniform values, converted from the wire's resolved parameters exactly as Godot's GLES3
//! material storage converts a `Variant` (drivers/gles3/storage/material_storage.cpp:49-349,
//! 717-794).

#[path = "alpha_range.rs"]
pub(super) mod alpha_range;

pub use super::globals::GlobalType;
use crate::state::{BlendMode, LightMode, Param, ParamValue, VariantType};
use gsw_canvas_draw_list::cover::AlphaUniform;
use gsw_canvas_draw_list::{
    ANISOTROPY_TEXTURE, BLACK_TEXTURE, NORMAL_TEXTURE, TRANSPARENT_TEXTURE, UniformValue,
    WHITE_TEXTURE,
};

/// How a uniform's GL values are stored.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum UniformKind {
    /// `bool` (GL int 0/1).
    Bool,
    /// `int`, `ivecN`.
    Int,
    /// `float`, `vecN`.
    Float,
}

/// A non-sampler uniform as the code declares it.
#[derive(Clone, PartialEq, Debug)]
pub struct UniformDecl {
    pub name: Box<str>,
    /// Its name in the module (`glslName`), where it differs from `name`: bindings carry it, the
    /// parameters, the globals table and the code's proofs go by `name`.
    pub glsl_name: Option<Box<str>>,
    pub kind: UniformKind,
    /// Components per element, 1 to 4.
    pub components: u32,
    /// `name[N]`'s N.
    pub array: Option<u32>,
    /// `instance uniform`: the item's value, not the material's.
    pub instance: bool,
    /// The value nothing set: the declared default, else Godot's unset value, flattened.
    pub unset: Vec<f64>,
    /// `global uniform`: the declared type; the value is the globals table's.
    pub global: Option<GlobalType>,
}

impl UniformDecl {
    /// The name the module declares it by.
    pub fn bound_name(&self) -> &str {
        self.glsl_name.as_deref().unwrap_or(&self.name)
    }

    fn len(&self) -> usize {
        self.components as usize * self.array.unwrap_or(1).max(1) as usize
    }
}

/// A `sampler2D` uniform: its hints (`None` when absent: Godot 4.5's canvas defaults are linear
/// and repeat disabled, `filter_from_uniform_canvas` / `repeat_from_uniform_canvas`,
/// material_storage.cpp:691-715).
#[derive(Clone, PartialEq, Debug)]
pub struct SamplerDecl {
    pub name: Box<str>,
    /// See [`UniformDecl::glsl_name`].
    pub glsl_name: Option<Box<str>>,
    pub linear: Option<bool>,
    pub repeat: Option<bool>,
    /// `canvas2d`: the filter hint is a mipmap one, and an anisotropic one. Without a hint a
    /// canvas sampler has neither (`filter_from_uniform_canvas`, material_storage.cpp:707-715).
    pub mipmaps: bool,
    pub anisotropic: bool,
    /// P3-TM: the draw-list default-texture id GLES3 binds when the material sets no texture
    /// (`default`: white, black, transparent, normal, anisotropy; material_storage.cpp:928-953).
    pub default: u32,
    /// `global uniform`: the texture is the globals table's.
    pub global: bool,
}

impl SamplerDecl {
    /// The name the module declares it by.
    pub fn bound_name(&self) -> &str {
        self.glsl_name.as_deref().unwrap_or(&self.name)
    }
}

/// A transpiled shader: the executor program id and what its code declares.
#[derive(Clone, PartialEq, Debug)]
pub struct ProgramInfo {
    pub program: u32,
    pub blend: BlendMode,
    pub light: LightMode,
    pub uniforms: Vec<UniformDecl>,
    pub samplers: Vec<SamplerDecl>,
    /// P3-ST: the code samples the screen (`hint_screen_texture`): `Some(mipmaps)`, `mipmaps`
    /// being GLES3's `uses_screen_texture_mipmaps` (a read screen sampler with a mipmap filter).
    /// The applier binds the back-buffer copy to `SCREEN_TEXTURE` and marks the draws where
    /// GLES3 takes the copy (rasterizer_canvas_gles3.cpp:426-533).
    pub screen: Option<bool>,
    /// P3-VX: the program has its own vertex stage (`vertexStage`: a `vertex()`, or
    /// `skip_vertex_transform`), which reads its canvas's transform and inverse from the binding
    /// (`gsw_canvas_matrix` / `gsw_canvas_inverse`).
    pub vertex: bool,
    /// P3-TM: the code reads `TIME`, which the executor sets from the list's shader time.
    pub time: bool,
    /// fragment() reads SPECULAR_SHININESS from the draw's canvas texture (`canvas2d`).
    pub maps: bool,
    /// The vertex stage may place a vertex somewhere other than where the builtin program places
    /// it (`item.xform · pos`): true unless [`vertex_keeps_positions`] proves otherwise from the
    /// code (by [`ProgramInfo::with_code`]; the transpiler's metadata does not carry it). Only
    /// meaningful with [`ProgramInfo::vertex`].
    pub vertex_moves: bool,
    /// The uniform the program's final alpha is a multiple of ([`alpha_uniform`], resolved
    /// against `uniforms` by [`ProgramInfo::with_code`]): a draw with it is a no-op where its
    /// binding holds 0 there (`gsw_canvas_draw_list::cover::noop`). None: not provable, or not
    /// derived (the transpiler's metadata does not carry it).
    pub alpha: Option<AlphaUniform>,
}

impl ProgramInfo {
    /// This program with the facts its Godot `code` proves (the code the adapter transpiled):
    /// [`ProgramInfo::alpha`], when [`alpha_uniform`] names a float uniform this program declares
    /// (not an array) with the component it reads; [`ProgramInfo::vertex_moves`] false when its
    /// vertex stage is a `vertex()` that [`vertex_keeps_positions`] proves leaves positions alone.
    pub fn with_code(mut self, code: &str) -> ProgramInfo {
        self.vertex_moves = !(self.vertex && vertex_keeps_positions(code));
        self.alpha = alpha_uniform(code).and_then(|a| {
            let (k, u) = self
                .uniforms
                .iter()
                .enumerate()
                .find(|(_, u)| *u.name == *a.name)?;
            (u.kind == UniformKind::Float
                && u.array.is_none()
                && u32::from(a.component) < u.components)
                .then_some(AlphaUniform {
                    uniform: u16::try_from(k).ok()?,
                    component: a.component,
                })
        });
        self
    }

    pub fn has_instance_uniforms(&self) -> bool {
        self.uniforms.iter().any(|u| u.instance)
    }

    /// `program` described by a transpiled item shader's metadata: `transpileGodotItemShader`'s
    /// result without its `glsl`, as JSON (`{blend, lightMode, uniforms: [{name, type,
    /// arrayLength?, instance, components, integer, unset}], samplers: [{name, filter,
    /// repeat}]}`).
    pub fn from_meta_json(program: u32, meta: &str) -> Result<ProgramInfo, String> {
        use crate::json::Doc;
        let doc =
            Doc::parse(meta.as_bytes()).map_err(|e| format!("program meta: {}", e.message))?;
        let root = doc.root();
        let str_of = |v, key: &str| -> Result<String, String> {
            doc.get(v, key)
                .and_then(|x| doc.as_str(x))
                .map(str::to_string)
                .ok_or_else(|| format!("program meta: {key} is not a string"))
        };
        let blend = match str_of(root, "blend")?.as_str() {
            "mix" => BlendMode::Mix,
            "add" => BlendMode::Add,
            "sub" => BlendMode::Sub,
            "mul" => BlendMode::Mul,
            "premul_alpha" => BlendMode::PremulAlpha,
            "disabled" => BlendMode::Disabled,
            other => return Err(format!("program meta: blend {other:?}")),
        };
        let light = match str_of(root, "lightMode")?.as_str() {
            "normal" => LightMode::Normal,
            "unshaded" => LightMode::Unshaded,
            "light_only" => LightMode::LightOnly,
            other => return Err(format!("program meta: lightMode {other:?}")),
        };
        let list = |key: &str| -> Result<Vec<crate::json::Value>, String> {
            doc.get(root, key)
                .and_then(|v| doc.arr(v))
                .map(|a| a.to_vec())
                .ok_or_else(|| format!("program meta: {key} is not an array"))
        };
        let mut uniforms = Vec::new();
        for u in list("uniforms")? {
            let ty = str_of(u, "type")?;
            let global = doc.get(u, "global").and_then(|v| doc.as_bool(v)) == Some(true);
            // Only a global may be unsigned, a boolean vector or a matrix.
            let global = global
                .then(|| {
                    GlobalType::parse(&ty)
                        .ok_or_else(|| format!("program meta: global uniform type {ty:?}"))
                })
                .transpose()?;
            let kind = match (global, ty.as_str()) {
                (Some(g), _) => g.kind(),
                (None, "bool") => UniformKind::Bool,
                (None, "int" | "ivec2" | "ivec3" | "ivec4") => UniformKind::Int,
                (None, "float" | "vec2" | "vec3" | "vec4") => UniformKind::Float,
                (None, other) => return Err(format!("program meta: uniform type {other:?}")),
            };
            let max = global.map_or(4, GlobalType::components);
            let components = doc
                .get(u, "components")
                .and_then(|v| doc.as_num(v))
                .filter(|n| (1.0..=f64::from(max)).contains(n))
                .ok_or("program meta: components")? as u32;
            let array = doc
                .get(u, "arrayLength")
                .and_then(|v| doc.as_num(v))
                .map(|n| n as u32);
            let unset = doc
                .get(u, "unset")
                .and_then(|v| doc.arr(v))
                .ok_or("program meta: unset")?
                .iter()
                .map(|x| doc.as_num(*x).ok_or("program meta: unset value"))
                .collect::<Result<Vec<f64>, _>>()?;
            uniforms.push(UniformDecl {
                name: str_of(u, "name")?.into(),
                glsl_name: doc.get(u, "glslName").and_then(|v| doc.as_str(v)).map(Into::into),
                kind,
                components,
                array,
                instance: doc
                    .get(u, "instance")
                    .and_then(|v| doc.as_bool(v))
                    .unwrap_or(false),
                unset,
                global,
            });
        }
        let mut samplers = Vec::new();
        for s in list("samplers")? {
            let filter = doc.get(s, "filter").and_then(|v| doc.as_str(v));
            // P3-TM: `default`; an older transpiler omits it (and admitted white only).
            let default = match doc.get(s, "default").and_then(|v| doc.as_str(v)) {
                None | Some("white") => WHITE_TEXTURE,
                Some("black") => BLACK_TEXTURE,
                Some("transparent") => TRANSPARENT_TEXTURE,
                Some("normal") => NORMAL_TEXTURE,
                Some("anisotropy") => ANISOTROPY_TEXTURE,
                Some(other) => return Err(format!("program meta: sampler default {other:?}")),
            };
            samplers.push(SamplerDecl {
                name: str_of(s, "name")?.into(),
                glsl_name: doc.get(s, "glslName").and_then(|v| doc.as_str(v)).map(Into::into),
                linear: filter.map(|f| f == "linear"),
                repeat: doc.get(s, "repeat").and_then(|v| doc.as_bool(v)),
                mipmaps: doc.get(s, "mipmaps").and_then(|v| doc.as_bool(v)) == Some(true),
                anisotropic: doc.get(s, "anisotropic").and_then(|v| doc.as_bool(v)) == Some(true),
                default,
                global: doc.get(s, "global").and_then(|v| doc.as_bool(v)) == Some(true),
            });
        }
        // P3-ST: `screenTexture` is null or {names, mipmaps}; an older transpiler omits it.
        let screen = match doc.get(root, "screenTexture") {
            None => None,
            Some(v) if doc.is_null(v) => None,
            Some(v) => Some(
                doc.get(v, "mipmaps")
                    .and_then(|m| doc.as_bool(m))
                    .ok_or("program meta: screenTexture.mipmaps")?,
            ),
        };
        // P3-VX: `vertexStage`; an older transpiler omits it (and refused every vertex()).
        let vertex = doc
            .get(root, "vertexStage")
            .and_then(|v| doc.as_bool(v))
            .unwrap_or(false);
        // P3-TM: `time`; an older transpiler omits it (and refused TIME).
        let time = doc
            .get(root, "time")
            .and_then(|v| doc.as_bool(v))
            .unwrap_or(false);
        Ok(ProgramInfo {
            program,
            blend,
            light,
            uniforms,
            samplers,
            screen,
            vertex,
            time,
            maps: doc.get(root, "specularShininess").and_then(|v| doc.as_bool(v)) == Some(true),
            vertex_moves: true,
            alpha: None,
        })
    }
}

/// What the adapter registered for one GRP1 hash.
#[derive(Clone, PartialEq, Debug)]
pub enum ProgramEntry {
    Ready(ProgramInfo),
    /// Not drawn with its code: the item draws without its material, as the native receiver
    /// draws a shaderless one. `reason` is `gsw-shader-transpile` (the transpiler or the GL
    /// compile refused it; `detail` says why) or `shader-withheld` (a `withheld` shader whose code
    /// no library supplied).
    Refused {
        reason: &'static str,
        detail: Box<str>,
    },
}

/// The receiver sabotage `vertex-flat-varyings` (P3-VX): `code` with every `varying` declared
/// `flat` (a `smooth` one turned `flat`, an unqualified one given `flat`), so a vertex stage's
/// outputs reach `fragment()` as the provoking vertex's value instead of interpolated. Both the
/// native receiver (before `shader_set_code`) and GSW (before its transpiler) apply it to the code
/// they are about to compile; a shader without varyings is returned unchanged.
pub fn flat_varyings(code: &str) -> String {
    let bytes = code.as_bytes();
    let word = |c: u8| c.is_ascii_alphanumeric() || c == b'_';
    let mut out = String::with_capacity(code.len() + 16);
    let mut last = 0;
    let mut i = 0;
    while let Some(at) = code[i..].find("varying") {
        let start = i + at;
        let end = start + "varying".len();
        i = end;
        if (start > 0 && word(bytes[start - 1]))
            || bytes.get(end).is_none_or(|c| !c.is_ascii_whitespace())
        {
            continue;
        }
        let mut next = end;
        while bytes.get(next).is_some_and(|c| c.is_ascii_whitespace()) {
            next += 1;
        }
        let mut token_end = next;
        while bytes.get(token_end).copied().is_some_and(word) {
            token_end += 1;
        }
        match &code[next..token_end] {
            "flat" => {}
            "smooth" => {
                out.push_str(&code[last..next]);
                out.push_str("flat");
                last = token_end;
            }
            _ => {
                out.push_str(&code[last..next]);
                out.push_str("flat ");
                last = next;
            }
        }
    }
    out.push_str(&code[last..]);
    out
}

/// P3-TM: the material parameter a native receiver's rewritten code reads in place of `TIME`
/// ([`host_time`]).
pub const HOST_TIME_PARAM: &str = "rs_host_time";

/// P3-TM: `code` with every `TIME` (an identifier outside comments, not after `.`, the capture's
/// own D11 scan) read from the uniform [`HOST_TIME_PARAM`] instead, declared right after the
/// `shader_type` statement. A native receiver compiles this so its draws follow the host's shader
/// time (which it sets as that material parameter per transaction) rather than its own
/// rasterizer's clock. Code without `TIME` is returned unchanged.
pub fn host_time(code: &str) -> String {
    let bytes = code.as_bytes();
    let word = |c: u8| c.is_ascii_alphanumeric() || c == b'_';
    let mut out = String::with_capacity(code.len() + 64);
    let mut last = 0;
    let mut i = 0;
    let mut declare_at: Option<usize> = None;
    let mut in_shader_type = false;
    let mut replaced = false;
    let mut prev_sig: u8 = 0; // the last non-space byte outside comments
    while i < bytes.len() {
        let c = bytes[i];
        if c == b'/' && bytes.get(i + 1) == Some(&b'/') {
            while i < bytes.len() && bytes[i] != b'\n' {
                i += 1;
            }
            continue;
        }
        if c == b'/' && bytes.get(i + 1) == Some(&b'*') {
            i += 2;
            while i < bytes.len() && !(bytes[i] == b'*' && bytes.get(i + 1) == Some(&b'/')) {
                i += 1;
            }
            i = (i + 2).min(bytes.len());
            continue;
        }
        if word(c) && (i == 0 || !word(bytes[i - 1])) {
            let mut end = i;
            while end < bytes.len() && word(bytes[end]) {
                end += 1;
            }
            let ident = &code[i..end];
            if ident == "shader_type" && declare_at.is_none() {
                in_shader_type = true;
            } else if ident == "TIME" && prev_sig != b'.' {
                out.push_str(&code[last..i]);
                out.push_str(HOST_TIME_PARAM);
                last = end;
                replaced = true;
            }
            prev_sig = bytes[end - 1];
            i = end;
            continue;
        }
        if c == b';' && in_shader_type {
            in_shader_type = false;
            declare_at = Some(i + 1);
        }
        if !c.is_ascii_whitespace() {
            prev_sig = c;
        }
        i += 1;
    }
    out.push_str(&code[last..]);
    if !replaced {
        return code.to_string();
    }
    // `declare_at` indexes `code`; map it into `out` (no replacement precedes `shader_type`'s `;`
    // in valid code, so the offsets agree up to there).
    let decl = format!("\nuniform float {HOST_TIME_PARAM};\n");
    match declare_at {
        Some(at) if at <= out.len() && code[..at] == out[..at] => {
            out.insert_str(at, &decl);
            out
        }
        _ => format!("{decl}{out}"),
    }
}

/// PSE: the function a gl_compatibility receiver's rewritten particles code calls in place of
/// `emit_subparticle` ([`without_subparticles`]).
pub const NO_SUBPARTICLE_FN: &str = "rs_emit_subparticle_off";

/// PSE: `code` (a `particles` shader) with every
/// `emit_subparticle` call (an identifier outside comments, not after `.`) calling
/// [`NO_SUBPARTICLE_FN`] instead, a top-level function with `emit_subparticle`'s signature that
/// emits nothing and returns `false`, declared before the first top-level definition (the first
/// `{` at depth 0 begins one: a function or a struct). GLES3 declares no `emit_subparticle`
/// (its particles template has no sub-emitter buffer; `ParticleProcessMaterial` writes no
/// sub-emitter code there, particle_process_material.cpp `is_low_end`), so code written for a
/// RendererRD host (Forward+, Mobile) fails to compile on a gl_compatibility receiver and its
/// emitters draw nothing. It is the only RendererRD-only particles builtin in 4.5.1
/// (`shader_types.cpp` declares it for every backend; RD's particles.glsl defines it, GLES3's
/// does not; every other particles built-in is renamed by both).
/// GLES3 ignores sub-emitters anyway (PM6a rule 10), so the stub changes no pixel such a
/// receiver could draw. `None` when the code calls no `emit_subparticle`.
pub fn without_subparticles(code: &str) -> Option<String> {
    let bytes = code.as_bytes();
    let word = |c: u8| c.is_ascii_alphanumeric() || c == b'_';
    let mut out = String::with_capacity(code.len() + 128);
    let mut last = 0;
    let mut i = 0;
    let mut depth: i32 = 0;
    let mut stmt_start: usize = 0; // where the current top-level statement began, in `code`
    let mut define_at: Option<usize> = None;
    let mut replaced = false;
    let mut prev_sig: u8 = 0;
    let mut line_start = true;
    while i < bytes.len() {
        let c = bytes[i];
        if c == b'/' && bytes.get(i + 1) == Some(&b'/') {
            while i < bytes.len() && bytes[i] != b'\n' {
                i += 1;
            }
            continue;
        }
        if c == b'/' && bytes.get(i + 1) == Some(&b'*') {
            i += 2;
            while i < bytes.len() && !(bytes[i] == b'*' && bytes.get(i + 1) == Some(&b'/')) {
                i += 1;
            }
            i = (i + 2).min(bytes.len());
            continue;
        }
        if c == b'#' && line_start {
            // A preprocessor line: skipped whole, and a top-level statement starts after it.
            while i < bytes.len() && bytes[i] != b'\n' {
                i += 1;
            }
            if depth == 0 {
                stmt_start = i;
            }
            continue;
        }
        if c == b'\n' {
            line_start = true;
            i += 1;
            continue;
        }
        if !c.is_ascii_whitespace() {
            line_start = false;
        }
        if word(c) && (i == 0 || !word(bytes[i - 1])) {
            let mut end = i;
            while end < bytes.len() && word(bytes[end]) {
                end += 1;
            }
            if &code[i..end] == "emit_subparticle" && prev_sig != b'.' {
                out.push_str(&code[last..i]);
                out.push_str(NO_SUBPARTICLE_FN);
                last = end;
                replaced = true;
            }
            prev_sig = bytes[end - 1];
            i = end;
            continue;
        }
        match c {
            b'{' => {
                if depth == 0 && define_at.is_none() {
                    define_at = Some(stmt_start);
                }
                depth += 1;
            }
            b'}' => {
                depth -= 1;
                if depth == 0 {
                    stmt_start = i + 1;
                }
            }
            b';' if depth == 0 => stmt_start = i + 1,
            _ => {}
        }
        if !c.is_ascii_whitespace() {
            prev_sig = c;
        }
        i += 1;
    }
    if !replaced {
        return None;
    }
    out.push_str(&code[last..]);
    let def = format!(
        "\nbool {NO_SUBPARTICLE_FN}(mat4 xform, vec3 velocity, vec4 color, vec4 custom, uint flags) {{\n\treturn false;\n}}\n"
    );
    // `define_at` indexes `code`; no replacement precedes the first top-level definition (a call
    // sits inside one), so the offsets agree up to there.
    match define_at {
        Some(at) if at <= out.len() && code[..at] == out[..at] => {
            out.insert_str(at, &def);
            Some(out)
        }
        _ => None,
    }
}

/// The text of [`curl_3d`](loop_turbulence) that `ParticleProcessMaterial` generates, and the
/// helper it calls. Only this meaning is replaced.
const CURL_3D: &str = "
vec3 noise_3x(vec4 p) {
	float s = noise(p);
	float s1 = noise(p + vec4(vec3(0.0), 1.7320508 * 2048.333333));
	float s2 = noise(p - vec4(vec3(0.0), 1.7320508 * 2048.333333));
	vec3 c = vec3(s, s1, s2);
	return c;
}
vec3 curl_3d(vec4 p, float c) {
	float epsilon = 0.001 + c;
	vec4 dx = vec4(epsilon, 0.0, 0.0, 0.0);
	vec4 dy = vec4(0.0, epsilon, 0.0, 0.0);
	vec4 dz = vec4(0.0, 0.0, epsilon, 0.0);
	vec3 x0 = noise_3x(p - dx).xyz;
	vec3 x1 = noise_3x(p + dx).xyz;
	vec3 y0 = noise_3x(p - dy).xyz;
	vec3 y1 = noise_3x(p + dy).xyz;
	vec3 z0 = noise_3x(p - dz).xyz;
	vec3 z1 = noise_3x(p + dz).xyz;
	float x = (y1.z - y0.z) - (z1.y - z0.y);
	float y = (z1.x - z0.x) - (x1.z - x0.z);
	float z = (x1.y - x0.y) - (y1.x - y0.x);
	return normalize(vec3(x, y, z));
}";

/// The same noise in one loop: `rs_curl_n[k]` is x0, x1, y0, y1, z0, z1. The curl never reads the
/// component of a sample's own axis, so 12 of the 18 are taken. The uniform keeps the count unknown
/// to the compiler, which would otherwise unroll the loop into the inlined copies this replaces.
/// The names cannot meet the shader's own uniforms, which a local may not redefine.
const CURL_3D_LOOP: &str = "vec3 curl_3d(vec4 p, float c) {
	float epsilon = 0.001 + c;
	vec3 rs_curl_n[6];
	int rs_curl_count = turbulence_noise_scale < -1.0e30 ? 11 : 12;
	for (int rs_curl_i = 0; rs_curl_i < rs_curl_count; rs_curl_i++) {
		int rs_curl_k = rs_curl_i / 2;
		int rs_curl_axis = rs_curl_k / 2;
		int rs_curl_j = (rs_curl_axis + 1 + (rs_curl_i & 1)) % 3;
		vec4 rs_curl_d = vec4(0.0);
		rs_curl_d[rs_curl_axis] = epsilon;
		vec4 rs_curl_p = (rs_curl_k & 1) == 0 ? p - rs_curl_d : p + rs_curl_d;
		if (rs_curl_j == 1) {
			rs_curl_p += vec4(vec3(0.0), 1.7320508 * 2048.333333);
		} else if (rs_curl_j == 2) {
			rs_curl_p -= vec4(vec3(0.0), 1.7320508 * 2048.333333);
		}
		rs_curl_n[rs_curl_k][rs_curl_j] = noise(rs_curl_p);
	}
	float x = (rs_curl_n[3].z - rs_curl_n[2].z) - (rs_curl_n[5].y - rs_curl_n[4].y);
	float y = (rs_curl_n[5].x - rs_curl_n[4].x) - (rs_curl_n[1].z - rs_curl_n[0].z);
	float z = (rs_curl_n[1].y - rs_curl_n[0].y) - (rs_curl_n[3].x - rs_curl_n[2].x);
	return normalize(vec3(x, y, z));
}";

/// `code` (a `particles` shader) with `ParticleProcessMaterial`'s turbulence noise computed in a
/// loop. Written out, its 4D noise is inlined for every sample, which some GLES3 drivers are very slow
/// to compile. `None` unless the code holds exactly the generated functions
/// (white space and comments aside) and declares the uniform the loop reads before them.
pub fn loop_turbulence(code: &str) -> Option<String> {
    use super::particles::switch_tokens;
    if !code.contains("curl_3d") || code.contains("rs_curl_") {
        return None;
    }
    let toks = switch_tokens(code);
    let known = switch_tokens(CURL_3D);
    let at = toks
        .windows(known.len())
        .position(|w| w[0].1 == 0 && w.iter().zip(&known).all(|(a, b)| a.0 == b.0))?;
    toks[..at].windows(4).find(|w| {
        w[0].1 == 0
            && w.iter()
                .map(|t| t.0)
                .eq(["uniform", "float", "turbulence_noise_scale", ";"])
    })?;
    let curl = known.windows(2).position(|w| w[1].0 == "curl_3d")?;
    let start = toks[at + curl].2;
    let end = toks[at + known.len() - 1].2 + 1;
    Some([&code[..start], CURL_3D_LOOP, &code[end..]].concat())
}

/// Sampler-gating switches in declaration order, with each bool array flattened: the values a
/// material sets, or the switches a shared shader allows (its variant key). Unrelated material
/// parameters do not enter it.
pub type ProcessSwitchValues = Vec<(String, Vec<bool>)>;

/// The curve and ramp samplers a shared process shader may allow. GLES3 guarantees 16 vertex
/// samplers, and `ParticleProcessMaterial` code can reach four whatever its switches are: the
/// emission points and normals, the orbit curve (its 3D path) and the engine's height field.
pub const MAX_SHARED_SAMPLERS: usize = 12;

/// Every sampler `ParticleProcessMaterial` code declares, one per switch besides those above and
/// [`UNREAD_SAMPLER`]. A shader with any other sampler may read more than its switches tell, so it is
/// never shared. That each of these is read behind its own switch only is taken from the generator.
const PROCESS_SAMPLERS: &[&str] = &[
    "emission_texture_normal",
    "emission_texture_points",
    "emission_texture_color",
    "color_ramp",
    "color_initial_ramp",
    "alpha_curve",
    "emission_curve",
    "linear_velocity_texture",
    "orbit_velocity_curve",
    "angular_velocity_texture",
    "linear_accel_texture",
    "radial_accel_texture",
    "tangent_accel_texture",
    "damping_texture",
    "angle_texture",
    "scale_curve",
    "hue_rot_curve",
    "animation_speed_curve",
    "animation_offset_curve",
    "radial_velocity_curve",
    "scale_over_velocity_curve",
    "directional_velocity_curve",
    "velocity_limit_curve",
    "turbulence_influence_over_life",
    "turbulence_color_ramp",
];

/// Declared by the generator and never read, so that no switch counts it.
const UNREAD_SAMPLER: &str = "turbulence_color_ramp";

/// `PARAM_ORBIT_VELOCITY`: its curve is one of the four samplers counted for every program.
const ORBIT: usize = 2;

/// Prefix of the constants that say which switches a shared shader allows.
const MAY: &str = "rs_may_";

/// Owned sampler-switch declaration, with the source ranges [`write_process_switches`] rewrites.
#[derive(Debug)]
pub struct ProcessSwitchDecl {
    name: String,
    range: std::ops::Range<usize>,
    /// The declared values as a parameter, for an array.
    default_array: Option<Param>,
    defaults: Vec<bool>,
    /// Every read of the switch, an array's with its index. `None`, for every switch of a shader
    /// alike, when the shader cannot be shared: each set of values then gets its own text.
    uses: Option<Vec<std::ops::Range<usize>>>,
}

/// Parse once when process code changes. Unsupported declarations retain the original shader.
pub fn process_switch_decls(code: &str) -> Option<Vec<ProcessSwitchDecl>> {
    #[cfg(test)]
    PROCESS_SWITCH_SCANS.with(|n| n.set(n.get() + 1));
    use super::particles::{switch_tokens, SWITCH_UNIFORMS};
    let toks = switch_tokens(code);
    let mut out = Vec::new();
    for (i, &(token, depth, start)) in toks.iter().enumerate() {
        if token != "uniform" || depth != 0 || toks.get(i + 1)?.0 != "bool" {
            continue;
        }
        // Qualified uniforms have global or per-instance ownership, not material values.
        // Keep the qualifier and declaration intact, and exclude the name from the vector.
        if i > 0 && matches!(toks[i - 1].0, "global" | "instance") {
            continue;
        }
        let name = toks.get(i + 2)?.0;
        if !SWITCH_UNIFORMS.iter().any(|(n, _, _)| *n == name)
            || !matches!(
                name,
                "use_tex_param"
                    | "use_color_ramp"
                    | "has_initial_ramp"
                    | "use_alpha_curve"
                    | "use_emission_curve"
                    | "use_limiter_curve"
                    | "has_emission_color"
                    | "turbulence_enabled"
            )
        {
            continue;
        }
        let end = (i + 3..toks.len()).find(|&j| toks[j].0 == ";" && toks[j].1 == 0)?;
        let mut j = i + 3;
        let array = toks[j].0 == "[";
        let len = if array {
            let size = toks.get(j + 1)?.0;
            let len = size.parse::<usize>().ok().or_else(|| {
                toks.windows(6).find_map(|t| {
                    (t[0].0 == "const"
                        && t[0].1 == 0
                        && t[1].0 == "int"
                        && t[2].0 == size
                        && t[3].0 == "="
                        && t[5].0 == ";")
                        .then(|| t[4].0.parse::<usize>().ok())
                        .flatten()
                })
            })?;
            if toks.get(j + 2)?.0 != "]" || len == 0 {
                return None;
            }
            j += 3;
            len
        } else {
            1
        };
        let mut defaults = vec![false; len];
        if let Some(eq) = (j..end).find(|&k| toks[k].0 == "=") {
            // Accept literal defaults only; never mistake `!true` or a larger expression for
            // the single literal inside it.
            let mut expr: Vec<&str> = toks[eq + 1..end].iter().map(|t| t.0).collect();
            if array {
                if expr.starts_with(&["bool", "["]) {
                    let close = expr.iter().position(|t| *t == "]")?;
                    expr.drain(..=close);
                }
                let (open, close) = (*expr.first()?, *expr.last()?);
                if !matches!((open, close), ("(", ")") | ("{", "}")) {
                    return None;
                }
                expr = expr[1..expr.len() - 1].to_vec();
            }
            if expr.len() != len * 2 - 1
                || expr.iter().enumerate().any(|(i, t)| {
                    if i % 2 == 0 {
                        !matches!(*t, "true" | "false")
                    } else {
                        *t != ","
                    }
                })
            {
                return None;
            }
            let literals: Vec<bool> = expr
                .iter()
                .filter_map(|t| match *t {
                    "true" => Some(true),
                    "false" => Some(false),
                    _ => None,
                })
                .collect();
            if literals.len() != len {
                return None;
            }
            defaults = literals;
        }
        out.push(ProcessSwitchDecl {
            name: name.to_owned(),
            range: start..toks[end].2 + 1,
            default_array: array.then(|| Param {
                name: name.into(),
                ty: VariantType::PackedInt32Array,
                value: ParamValue::Flat(
                    defaults.iter().map(|on| f64::from(u8::from(*on))).collect(),
                ),
            }),
            defaults,
            uses: process_switch_uses(&toks, end, name, array),
        });
    }
    let shared = out.iter().all(|decl| decl.uses.is_some())
        // Newer engines read global parameters from a texture, one more than the limit counts.
        && !toks.iter().any(|t| t.0.starts_with(MAY) || t.0 == "global")
        && toks.iter().filter(|t| t.0 == UNREAD_SAMPLER).count() <= 1
        && (0..toks.len())
            .filter(|i| toks[*i].0 == "uniform")
            .all(|i| {
                // An optional precision, the type and the name; an array would take several units.
                let word = |at: usize| toks.get(at).map_or("", |t| t.0);
                let at = i + 1 + usize::from(matches!(word(i + 1), "lowp" | "mediump" | "highp"));
                !word(at).contains("sampler")
                    || (word(at) == "sampler2D"
                        && PROCESS_SAMPLERS.contains(&word(at + 1))
                        && word(at + 2) != "[")
            });
    if !shared {
        out.iter_mut().for_each(|decl| decl.uses = None);
    }
    Some(out)
}

/// The reads of switch `name` after token `from`. `None` when one cannot be guarded in place: a
/// second declaration of the name, a write, or an array read that is not one plain element.
fn process_switch_uses(
    toks: &[(&str, i32, usize)],
    from: usize,
    name: &str,
    array: bool,
) -> Option<Vec<std::ops::Range<usize>>> {
    let word = |t: &str| t.starts_with(|c: char| c.is_ascii_alphanumeric() || c == '_');
    let mut out = Vec::new();
    let mut in_struct = None;
    for i in from..toks.len() {
        let (token, depth, start) = toks[i];
        if token == "struct" {
            in_struct = Some(depth);
        } else if token == "}" && in_struct == Some(depth) {
            in_struct = None;
        }
        if token != name || toks[i - 1].0 == "." {
            continue;
        }
        let before = toks[i - 1].0;
        if in_struct.is_some()
            || before == "]"
            || (word(before) && !matches!(before, "return" | "else"))
        {
            return None;
        }
        let last = if array {
            if toks.get(i + 1)?.0 != "[" || !word(toks.get(i + 2)?.0) || toks.get(i + 3)?.0 != "]" {
                return None;
            }
            i + 3
        } else {
            i
        };
        if toks.get(last + 1)?.0 == "=" && toks.get(last + 2)?.0 != "=" {
            return None;
        }
        out.push(start..toks[last].2 + toks[last].0.len());
    }
    Some(out)
}

/// Resolve sampler-gating bools from a material, using declared defaults for unset parameters
/// and zero for missing array elements, as Godot's uniform upload does. Arrays may have literal
/// sizes or a named literal `const int` size. Unsupported declarations return `None` so callers
/// can retain the original shader instead of changing its meaning.
pub fn process_switch_values(code: &str, params: &[Param]) -> Option<ProcessSwitchValues> {
    Some(process_switch_values_from_decls(
        &process_switch_decls(code)?,
        params,
    ))
}

#[cfg(test)]
thread_local! {
    static PROCESS_SWITCH_SCANS: std::cell::Cell<usize> = const { std::cell::Cell::new(0) };
}

/// Resolve a variant key from cached declarations, without reading or tokenising source code.
pub fn process_switch_values_from_decls(
    decls: &[ProcessSwitchDecl],
    params: &[Param],
) -> ProcessSwitchValues {
    decls
        .iter()
        .map(|decl| {
            // Resolve the name once per declaration; numeric values are borrowed.
            let source = param(params, &decl.name).and_then(|p| numbers(&p.value));
            let values = (0..decl.defaults.len())
                .map(|i| match source {
                    Some(v) => v.get(i).is_some_and(|x| *x != 0.0),
                    None => decl.defaults[i],
                })
                .collect();
            (decl.name.clone(), values)
        })
        .collect()
}

/// Whether a process shader written for `allowed` draws a material with these parameters: a shared
/// one when it allows every switch the material turns on, any other when the values are the same.
/// Reads cached declarations only, without allocating.
pub fn process_switches_fit(
    decls: &[ProcessSwitchDecl],
    params: &[Param],
    allowed: &ProcessSwitchValues,
) -> bool {
    decls.len() == allowed.len()
        && decls.iter().zip(allowed).all(|(decl, (name, allowed))| {
            let source = param(params, &decl.name).and_then(|p| numbers(&p.value));
            name == &decl.name
                && allowed.len() == decl.defaults.len()
                && allowed.iter().enumerate().all(|(i, allowed)| {
                    let on = match source {
                        Some(v) => v.get(i).is_some_and(|x| *x != 0.0),
                        None => decl.defaults[i],
                    };
                    on == *allowed || (*allowed && decl.uses.is_some())
                })
        })
}

/// The switch arrays these parameters leave out, with their declared values, for a shared shader.
/// They must be sent: a GLES3 material that loses a boolean array keeps some of its old elements.
pub fn unset_switch_arrays<'a>(
    decls: &'a [ProcessSwitchDecl],
    params: &'a [Param],
) -> impl Iterator<Item = &'a Param> {
    decls
        .iter()
        .filter(|decl| decl.uses.is_some())
        .filter_map(|decl| decl.default_array.as_ref())
        .filter(|p| param(params, &p.name).is_none_or(|p| matches!(p.value, ParamValue::Nil)))
}

/// The switches a new process shader allows: those `needed`, joined by each of the `known`
/// materials' sets that still fits in [`MAX_SHARED_SAMPLERS`], in order. A material that needs more
/// than that gets exactly its own, as does every material of a shader that cannot be shared.
pub fn shared_process_switches(
    decls: &[ProcessSwitchDecl],
    needed: ProcessSwitchValues,
    known: impl Iterator<Item = ProcessSwitchValues>,
) -> ProcessSwitchValues {
    if decls.iter().any(|decl| decl.uses.is_none()) {
        return needed;
    }
    // Turbulence has no sampler of its own.
    let samplers = |values: &ProcessSwitchValues| {
        values
            .iter()
            .filter(|(name, _)| name != "turbulence_enabled")
            .flat_map(|(name, v)| v.iter().enumerate().map(move |(i, on)| (name, i, *on)))
            .filter(|(name, i, on)| *on && !(*name == "use_tex_param" && *i == ORBIT))
            .count()
    };
    let mut allowed = needed;
    for values in known {
        let mut wider = allowed.clone();
        for ((_, into), (_, from)) in wider.iter_mut().zip(&values) {
            for (into, from) in into.iter_mut().zip(from) {
                *into |= from;
            }
        }
        if samplers(&wider) <= MAX_SHARED_SAMPLERS {
            allowed = wider;
        }
    }
    allowed
}

/// `code` limited to the sampler-gating switches in `allowed`, so a GLES3 linker drops the samplers
/// behind the others. In a shared shader the switches stay uniforms and every read is guarded by a
/// constant: one text serves every material that [fits](process_switches_fit). Otherwise the
/// switches themselves become constants, and only their declarations change. `decls` must be parsed
/// from this exact source. `None` when there is no switch or `allowed` has another shape.
pub fn write_process_switches(
    code: &str,
    decls: &[ProcessSwitchDecl],
    allowed: &ProcessSwitchValues,
) -> Option<String> {
    if decls.is_empty() || decls.len() != allowed.len() {
        return None;
    }
    let mut edits: Vec<(std::ops::Range<usize>, String)> = Vec::new();
    for (decl, (name, allowed)) in decls.iter().zip(allowed) {
        if name != &decl.name || allowed.len() != decl.defaults.len() {
            return None;
        }
        let constant = |name: &str| {
            if decl.default_array.is_none() {
                return format!("const bool {name} = {};", allowed[0]);
            }
            let n = allowed.len();
            let values: Vec<_> = allowed.iter().map(bool::to_string).collect();
            format!("const bool {name}[{n}] = bool[{n}]({});", values.join(", "))
        };
        let Some(uses) = &decl.uses else {
            edits.push((decl.range.clone(), constant(name)));
            continue;
        };
        let end = decl.range.end;
        edits.push((end..end, format!(" {}", constant(&format!("{MAY}{name}")))));
        for at in uses {
            let read = &code[at.clone()];
            edits.push((at.clone(), format!("({MAY}{read} && {read})")));
        }
    }
    edits.sort_by_key(|(at, _)| at.start);
    let mut out = String::with_capacity(code.len() + 4096);
    let mut last = 0;
    for (at, text) in edits {
        out.push_str(&code[last..at.start]);
        out.push_str(&text);
        last = at.end;
    }
    out.push_str(&code[last..]);
    Some(out)
}

/// The uniform a `canvas_item` shader's final alpha provably is a multiple of: [`alpha_uniform`].
#[derive(Clone, Debug, PartialEq)]
pub struct AlphaRef {
    /// The uniform's name, as declared.
    pub name: Box<str>,
    /// The component read: 0 for a `float`, the swizzle's for one component of a `vecN`, 3 for
    /// a whole `vec4` assigned to `COLOR`.
    pub component: u8,
    /// Its type's components (1 for `float`).
    pub components: u8,
    /// Its declared default when that is a plain number (for a stand-in program's metadata).
    pub default: Option<f64>,
    /// `instance uniform`.
    pub instance: bool,
}

/// Numeric declarations for offline synthetic programs, independent of current material values.
/// This accepts the transpiler's literal defaults and Godot's unset source-colour alpha. A
/// declaration whose type/default cannot be represented is omitted; range proofs require every
/// numeric declaration to have a binding, so such an omission cannot prove a no-op.
pub fn synthetic_uniforms(code: &str) -> Vec<UniformDecl> {
    let Some(t) = tokens(code) else {
        return Vec::new();
    };
    let mut out = Vec::new();
    let mut depth = 0i32;
    for (i, token) in t.iter().enumerate() {
        match token {
            Tok::Punct("{") => depth += 1,
            Tok::Punct("}") => depth -= 1,
            Tok::Word("uniform") if depth == 0 => {
                let end = t[i + 1..].iter().position(|x| *x == Tok::Punct(";"));
                let Some(end) = end else { continue };
                let mut decl = &t[i + 1..i + 1 + end];
                if matches!(decl.first(), Some(Tok::Word("lowp" | "mediump" | "highp"))) {
                    decl = &decl[1..];
                }
                let [Tok::Word(ty), Tok::Word(name), rest @ ..] = decl else {
                    continue;
                };
                let (kind, n) = match *ty {
                    "bool" => (UniformKind::Bool, 1),
                    "int" => (UniformKind::Int, 1),
                    "ivec2" => (UniformKind::Int, 2),
                    "ivec3" => (UniformKind::Int, 3),
                    "ivec4" => (UniformKind::Int, 4),
                    _ => match float_components(ty) {
                        Some(n) => (UniformKind::Float, usize::from(n)),
                        None => continue,
                    },
                };
                if rest.first() == Some(&Tok::Punct("[")) {
                    continue;
                }
                if i > 0 && t[i - 1] == Tok::Word("global") {
                    continue;
                }
                let instance = i > 0 && t[i - 1] == Tok::Word("instance");
                let source_color = rest.contains(&Tok::Word("source_color"));
                let unset = if let Some(eq) = rest.iter().position(|x| *x == Tok::Punct("=")) {
                    let mut value = &rest[eq + 1..];
                    let constructor =
                        matches!(value, [Tok::Word(c), Tok::Punct("("), ..] if c == ty);
                    if constructor {
                        if value.last() != Some(&Tok::Punct(")")) {
                            continue;
                        }
                        value = &value[2..value.len() - 1];
                    } else if n != 1 {
                        continue;
                    }
                    let mut values = Vec::new();
                    for arg in value.split(|x| *x == Tok::Punct(",")) {
                        let number = match arg {
                            [Tok::Word("true")] => Some(1.0),
                            [Tok::Word("false")] => Some(0.0),
                            [Tok::Num(x)] | [Tok::Punct("+"), Tok::Num(x)] => x.parse::<f64>().ok(),
                            [Tok::Punct("-"), Tok::Num(x)] => x.parse::<f64>().ok().map(|v| -v),
                            _ => None,
                        };
                        let Some(number) = number.filter(|v| v.is_finite()) else {
                            break;
                        };
                        values.push(number);
                    }
                    // Reject the whole default if any argument was unsupported.
                    let count = value.split(|x| *x == Tok::Punct(",")).count();
                    if values.len() != count {
                        continue;
                    }
                    if constructor && values.len() == 1 {
                        values.resize(n, values[0]);
                    }
                    if values.len() != n {
                        continue;
                    }
                    values
                } else {
                    let mut values = vec![0.0; n];
                    if *ty == "vec4" && source_color {
                        values[3] = 1.0;
                    }
                    values
                };
                out.push(UniformDecl {
                    name: (*name).into(),
                    glsl_name: None,
                    kind,
                    components: n as u32,
                    array: None,
                    instance,
                    unset,
                    global: None,
                });
            }
            _ => {}
        }
    }
    out
}

/// One token of shader code: an identifier or keyword, a number, or one punctuator (`*=`, `==`
/// and the other two-character operators kept whole).
#[derive(Clone, Copy, PartialEq, Debug)]
enum Tok<'a> {
    Word(&'a str),
    Num(&'a str),
    Punct(&'a str),
}

/// `code` without comments, as tokens; None when it holds anything a token-level reading cannot
/// vouch for (a preprocessor line, a string, a stray character).
fn tokens(code: &str) -> Option<Vec<Tok<'_>>> {
    let b = code.as_bytes();
    let mut out = Vec::new();
    let mut i = 0;
    let mut line_start = true;
    while i < b.len() {
        let c = b[i];
        if c == b'\n' {
            line_start = true;
            i += 1;
            continue;
        }
        if c.is_ascii_whitespace() {
            i += 1;
            continue;
        }
        if b[i..].starts_with(b"//") {
            while i < b.len() && b[i] != b'\n' {
                i += 1;
            }
            continue;
        }
        if b[i..].starts_with(b"/*") {
            let end = code[i + 2..].find("*/")?;
            i += 2 + end + 2;
            continue;
        }
        // The scene layer's include markers (`@@>path`, `@@<path`) stand on their own lines.
        if line_start && b[i..].starts_with(b"@@") {
            while i < b.len() && b[i] != b'\n' {
                i += 1;
            }
            continue;
        }
        line_start = false;
        if c == b'#' || c == b'"' {
            return None;
        }
        let start = i;
        if c.is_ascii_alphabetic() || c == b'_' {
            while i < b.len() && (b[i].is_ascii_alphanumeric() || b[i] == b'_') {
                i += 1;
            }
            out.push(Tok::Word(&code[start..i]));
        } else if c.is_ascii_digit() || (c == b'.' && b.get(i + 1).is_some_and(u8::is_ascii_digit))
        {
            while i < b.len() && (b[i].is_ascii_alphanumeric() || b[i] == b'.') {
                // An exponent's sign belongs to the number.
                if (b[i] == b'e' || b[i] == b'E')
                    && matches!(b.get(i + 1), Some(b'+' | b'-'))
                    && !code[start..i].starts_with("0x")
                {
                    i += 1;
                }
                i += 1;
            }
            out.push(Tok::Num(&code[start..i]));
        } else {
            const TWO: [&str; 18] = [
                "*=", "/=", "+=", "-=", "%=", "==", "!=", "<=", ">=", "&&", "||", "^^", "++", "--",
                "<<", ">>", "&=", "|=",
            ];
            let two = code.get(i..i + 2).filter(|t| TWO.contains(t));
            let len = two.map_or(1, str::len);
            if !c.is_ascii_punctuation() {
                return None;
            }
            out.push(Tok::Punct(&code[i..i + len]));
            i += len;
        }
    }
    Some(out)
}

/// Whether a `canvas_item` shader's vertex stage provably places every vertex where the builtin
/// program does: the code defines `void vertex()` at its top level and never names `VERTEX`,
/// `POINT_SIZE` or `skip_vertex_transform`, anywhere outside comments, and holds no preprocessor
/// line or string ([`tokens`] refuses both, so no macro can spell those names in).
///
/// Godot 4.5.1's `canvas_item` vertex built-ins writable by code are `VERTEX`, `UV`, `COLOR` and
/// `POINT_SIZE` (servers/rendering/shader_types.cpp:266-280; `MODEL_MATRIX`, `CANVAS_MATRIX`,
/// `SCREEN_MATRIX` and the rest are constants). `UV` and `COLOR` change what a fragment reads, not
/// where it is; `POINT_SIZE` only sizes point primitives, refused anyway. Any mention of `VERTEX`
/// counts, in any function (a helper taking it `inout` included), so the vertex stage hands the
/// position on as it received it. Without `skip_vertex_transform` the executor's wrapper then
/// computes `canvas · (canvas⁻¹ · final) · pos`, or with `world_vertex_coords` the same product
/// applied before `vertex()` instead of after: the builtin's `final · pos` up to float rounding,
/// which the draw-list bounds account for (`gsw_canvas_draw_list::cover::draw_bounds`).
/// Comments are stripped, so a comment naming `VERTEX` proves nothing either way.
pub fn vertex_keeps_positions(code: &str) -> bool {
    let Some(t) = tokens(code) else {
        return false;
    };
    if t.iter().any(|x| {
        matches!(
            x,
            Tok::Word("VERTEX" | "POINT_SIZE" | "skip_vertex_transform")
        )
    }) {
        return false;
    }
    let mut depth = 0i32;
    let mut stages = 0;
    for (i, x) in t.iter().enumerate() {
        match x {
            Tok::Punct("{") => depth += 1,
            Tok::Punct("}") => depth -= 1,
            Tok::Word("vertex")
                if depth == 0
                    && i.checked_sub(1).map(|k| t[k]) == Some(Tok::Word("void"))
                    && t.get(i + 1) == Some(&Tok::Punct("("))
                    && t.get(i + 2) == Some(&Tok::Punct(")"))
                    && t.get(i + 3) == Some(&Tok::Punct("{")) =>
            {
                stages += 1;
            }
            _ => {}
        }
    }
    depth == 0 && stages == 1
}

/// The type names a uniform the fact can read may have, with their component counts.
fn float_components(ty: &str) -> Option<u8> {
    match ty {
        "float" => Some(1),
        "vec2" => Some(2),
        "vec3" => Some(3),
        "vec4" => Some(4),
        _ => None,
    }
}

/// The component index a one-letter swizzle names.
fn swizzle(s: &str) -> Option<u8> {
    match s {
        "x" | "r" | "s" => Some(0),
        "y" | "g" | "t" => Some(1),
        "z" | "b" | "p" => Some(2),
        "w" | "a" | "q" => Some(3),
        _ => None,
    }
}

/// The uniform a `canvas_item` shader's final `COLOR.a` provably is a multiple of, when the
/// code's shape proves it; None for every shape it does not recognise.
///
/// Recognised: `fragment()`'s last statement, at the top level of its body, is one of
/// - `COLOR.a = P;` or `COLOR.a *= P;` (`.w` alike), with `P` a product (`*` only) of factors
///   finite by construction (numeric literals, declared uniforms, `COLOR`, `texture()` and
///   `textureLod()` samples, each whole or swizzled; no local, other call, parenthesis or
///   division, since `0 * inf` is NaN), one of which is a scalar uniform reference `U`: a `float`
///   uniform's name, or one component of a `vecN` uniform (`tint.a`);
/// - `COLOR = P;` or `COLOR *= P;` with `P` such a product (every component is `U` times
///   something), or with `P` a whole `vec4` uniform, alone or times `COLOR` (its alpha is
///   `U.a` times that);
/// - `COLOR = vec4(..., P);`, its last argument such a product (the alpha it supplies) and
///   every other argument a product of such finite factors (the colour is premultiplied by it).
///
/// and the body holds no `return` (which could skip that statement), the code no preprocessor
/// line, the uniform is `uniform`/`instance uniform`/`global uniform` (not an array; the binding
/// holds a global's value as it holds a material's), and neither it
/// nor `COLOR` is declared anew in the body (every use outside the last statement follows an
/// operator or an opening parenthesis). A scalar factor of 0 makes the product 0 whatever its
/// other (finite) factors are, matrices included, and the store is the statement's last effect,
/// so the alpha the program leaves is 0 wherever `U` is: the executor then multiplies by the
/// post-modulate and premultiplies, which keeps it 0. `light()` never runs in an item-space
/// renderer, and `vertex()` writes no fragment alpha. What earlier statements leave in `COLOR`
/// (read by `COLOR.a *= U`, or premultiplied after `COLOR.a = U`) and the values materials give
/// uniforms are taken to be finite: GLSL ES 3.00 leaves arithmetic on an infinity or a NaN
/// undefined, in Godot's renderer as in the executor, so no defined pixel rests on one.
pub fn alpha_uniform(code: &str) -> Option<AlphaRef> {
    let t = tokens(code)?;
    // Top-level declarations and the fragment body.
    let mut uniforms: Vec<(Box<str>, u8, Option<f64>, bool)> = Vec::new();
    let mut body: Option<(usize, usize)> = None;
    let (mut i, mut depth) = (0usize, 0i32);
    while i < t.len() {
        match t[i] {
            Tok::Punct("{") => depth += 1,
            Tok::Punct("}") => depth -= 1,
            _ if depth != 0 => {}
            Tok::Word("uniform") => {
                let qualifier = i.checked_sub(1).map(|k| t[k]);
                let instance = qualifier == Some(Tok::Word("instance"));
                let mut k = i + 1;
                while matches!(t.get(k), Some(Tok::Word("lowp" | "mediump" | "highp"))) {
                    k += 1;
                }
                if let (Some(Tok::Word(ty)), Some(Tok::Word(name))) = (t.get(k), t.get(k + 1)) {
                    let array = t.get(k + 2) == Some(&Tok::Punct("["));
                    if let (Some(n), false) = (float_components(ty), array) {
                        // A default: `= <number>;` at the end of the declaration.
                        let end = t[k..]
                            .iter()
                            .position(|x| *x == Tok::Punct(";"))
                            .map(|e| k + e);
                        let default = end.and_then(|e| match &t[k + 2..e] {
                            [.., Tok::Punct("="), Tok::Num(v)] => {
                                v.trim_end_matches('f').parse::<f64>().ok()
                            }
                            _ => None,
                        });
                        uniforms.push(((*name).into(), n, default, instance));
                    }
                }
            }
            Tok::Word("fragment")
                if t.get(i.wrapping_sub(1)) == Some(&Tok::Word("void"))
                    && t.get(i + 1) == Some(&Tok::Punct("("))
                    && t.get(i + 2) == Some(&Tok::Punct(")"))
                    && t.get(i + 3) == Some(&Tok::Punct("{")) =>
            {
                if body.is_some() {
                    return None;
                }
                let open = i + 3;
                let mut d = 0i32;
                let close = (open..t.len()).find(|&k| {
                    match t[k] {
                        Tok::Punct("{") => d += 1,
                        Tok::Punct("}") => d -= 1,
                        _ => {}
                    }
                    d == 0
                })?;
                body = Some((open + 1, close));
                i = close;
                continue;
            }
            _ => {}
        }
        i += 1;
    }
    let (b0, b1) = body?;
    let body = &t[b0..b1];
    if body.contains(&Tok::Word("return")) {
        return None;
    }
    // The last statement: from after the previous `;`, `{` or `}` at the body's top level.
    let (last, before) = {
        let [rest @ .., Tok::Punct(";")] = body else {
            return None;
        };
        let mut d = 0i32;
        let mut start = 0;
        for k in (0..rest.len()).rev() {
            match rest[k] {
                Tok::Punct(")" | "]") => d += 1,
                Tok::Punct("(" | "[") => d -= 1,
                Tok::Punct("}") if d == 0 => {
                    start = k + 1;
                    break;
                }
                Tok::Punct("}") => d += 1,
                Tok::Punct("{") if d == 0 => {
                    start = k + 1;
                    break;
                }
                Tok::Punct("{") => d -= 1,
                Tok::Punct(";") if d == 0 => {
                    start = k + 1;
                    break;
                }
                _ => {}
            }
        }
        (&rest[start..], &body[..start])
    };
    let uniform = |name: &str| uniforms.iter().find(|u| &*u.0 == name);
    // A scalar uniform reference: the factor's tokens, whole.
    let scalar = |f: &[Tok]| -> Option<(Box<str>, u8)> {
        match *f {
            [Tok::Word(n)] => uniform(n).filter(|u| u.1 == 1).map(|u| (u.0.clone(), 0)),
            [Tok::Word(n), Tok::Punct("."), Tok::Word(s)] => {
                let u = uniform(n).filter(|u| u.1 > 1)?;
                let c = swizzle(s).filter(|c| *c < u.1)?;
                Some((u.0.clone(), c))
            }
            _ => None,
        }
    };
    // `P`'s factors (split at top-level `*`), or None if anything but `*` joins them.
    let factors = |p: &'_ [Tok<'_>]| -> Option<Vec<std::ops::Range<usize>>> {
        if p.is_empty() {
            return None;
        }
        let mut out = Vec::new();
        let (mut d, mut from) = (0i32, 0usize);
        for (k, x) in p.iter().enumerate() {
            match x {
                Tok::Punct("(" | "[") => d += 1,
                Tok::Punct(")" | "]") => d -= 1,
                Tok::Punct("*") if d == 0 => {
                    out.push(from..k);
                    from = k + 1;
                }
                Tok::Punct(".") => {}
                Tok::Punct(_) if d == 0 => return None,
                _ => {}
            }
        }
        out.push(from..p.len());
        out.iter().all(|r| !r.is_empty()).then_some(out)
    };
    // A factor that is finite by construction, so a zero beside it keeps the product 0 (`0 * inf`
    // is NaN): a numeric literal that fits a float, a declared uniform or COLOR (whole or
    // swizzled), or a `texture()` / `textureLod()` sample (whole or swizzled). Locals, calls of
    // anything else, parentheses and division are refused: none is bounded here.
    let swizzled = |rest: &[Tok]| match rest {
        [] => true,
        [Tok::Punct("."), Tok::Word(s)] => s.chars().all(|c| "xyzwrgbastpq".contains(c)),
        _ => false,
    };
    let finite = |f: &[Tok]| -> bool {
        match f {
            [Tok::Num(v)] => v
                .trim_end_matches(['f', 'F', 'u', 'U'])
                .parse::<f64>()
                .is_ok_and(|x| (x as f32).is_finite()),
            [Tok::Word(n), rest @ ..] if *n == "COLOR" || uniform(n).is_some() => swizzled(rest),
            [Tok::Word("texture" | "textureLod"), Tok::Punct("("), rest @ ..] => {
                // The call's own closing parenthesis, then at most a swizzle.
                let mut d = 1i32;
                let Some(close) = rest.iter().position(|x| {
                    match x {
                        Tok::Punct("(" | "[") => d += 1,
                        Tok::Punct(")" | "]") => d -= 1,
                        _ => {}
                    }
                    d == 0
                }) else {
                    return false;
                };
                swizzled(&rest[close + 1..])
            }
            _ => false,
        }
    };
    // A product of finite factors, one of them a scalar uniform reference.
    let scalar_factor = |p: &[Tok]| -> Option<(Box<str>, u8)> {
        let fs = factors(p)?;
        if !fs.iter().all(|r| finite(&p[r.clone()])) {
            return None;
        }
        fs.into_iter().find_map(|r| scalar(&p[r]))
    };
    let found = match last {
        [Tok::Word("COLOR"), Tok::Punct("."), Tok::Word(s), Tok::Punct("=" | "*="), p @ ..]
            if swizzle(s) == Some(3) =>
        {
            scalar_factor(p)
        }
        [Tok::Word("COLOR"), Tok::Punct("="), Tok::Word("vec4"), Tok::Punct("("), args @ .., Tok::Punct(")")] =>
        {
            // The parentheses must be the call's own: `vec4(a) * vec4(b)` is a product.
            let mut d = 0i32;
            for x in args {
                match x {
                    Tok::Punct("(" | "[") => d += 1,
                    Tok::Punct(")" | "]") => d -= 1,
                    _ => {}
                }
                if d < 0 {
                    return None;
                }
            }
            // The last top-level argument.
            let mut d = 0i32;
            let at = (0..args.len())
                .rev()
                .find(|&k| {
                    match args[k] {
                        Tok::Punct(")" | "]") => d += 1,
                        Tok::Punct("(" | "[") => d -= 1,
                        _ => {}
                    }
                    d == 0 && args[k] == Tok::Punct(",")
                })
                .map_or(0, |k| k + 1);
            if d != 0 {
                return None;
            }
            // The colour arguments are premultiplied by the alpha: finite products too.
            let mut from = 0;
            let mut d = 0i32;
            for (k, x) in args[..at].iter().enumerate() {
                match x {
                    Tok::Punct("(" | "[") => d += 1,
                    Tok::Punct(")" | "]") => d -= 1,
                    Tok::Punct(",") if d == 0 => {
                        let fs = factors(&args[from..k])?;
                        if !fs.iter().all(|r| finite(&args[from..k][r.clone()])) {
                            return None;
                        }
                        from = k + 1;
                    }
                    _ => {}
                }
            }
            scalar_factor(&args[at..])
        }
        [Tok::Word("COLOR"), Tok::Punct("=" | "*="), p @ ..] => scalar_factor(p).or_else(|| {
            // A whole vec4 uniform, alone or times COLOR.
            let fs = factors(p)?;
            let mut u = None;
            for r in fs {
                match p[r] {
                    [Tok::Word("COLOR")] => {}
                    [Tok::Word(n)] if u.is_none() => {
                        u = Some(uniform(n).filter(|x| x.1 == 4)?.0.clone());
                    }
                    _ => return None,
                }
            }
            u.map(|n| (n, 3))
        }),
        _ => None,
    };
    let (name, component) = found?;
    // Neither the uniform nor COLOR declared anew before the statement (a use after a type name
    // or a comma could be a declaration), and the statement itself starts at COLOR.
    let redeclared = |w: &str| {
        before.iter().enumerate().any(|(k, x)| {
            *x == Tok::Word(w) && k > 0 && matches!(before[k - 1], Tok::Word(_) | Tok::Punct(","))
        })
    };
    if redeclared(&name) || redeclared("COLOR") {
        return None;
    }
    let u = uniform(&name)?;
    Some(AlphaRef {
        name,
        component,
        components: u.1,
        default: u.2,
        instance: u.3,
    })
}

/// A wire parameter's numbers, flattened (a packed array's elements in order).
fn numbers(value: &ParamValue) -> Option<&[f64]> {
    match value {
        ParamValue::Nil | ParamValue::Tex(_) => None,
        ParamValue::Scalar(v) => Some(std::slice::from_ref(v)),
        ParamValue::Flat(v) => Some(v),
        ParamValue::Nested { values, .. } => Some(values),
    }
}

/// The GL value of `decl` for the wire parameter `param` (absent or `nil`: not set), as
/// `_fill_std140_variant_ubo_value` writes it: the parameter's components in order, an element
/// whose source is short zero-filled (`write_array_std140`), floats rounded to f32, ints truncated
/// toward zero (Variant's float to int), bools any non-zero. Unset: [`UniformDecl::unset`].
pub fn uniform_value(decl: &UniformDecl, param: Option<&Param>) -> UniformValue {
    let len = decl.len();
    let source: Vec<f64> = match param.and_then(|p| numbers(&p.value).map(|v| (p.ty, v))) {
        Some((ty, v)) => {
            let n = decl.components as usize;
            let mut out = vec![0.0; len];
            if decl.array.is_some()
                && ty == VariantType::PackedColorArray
                && decl.kind == UniformKind::Float
                && n == 3
            {
                // A Color converts to RGB for vec3. Consume its alpha at the source stride.
                for (dst, rgba) in out.chunks_exact_mut(n).zip(v.chunks_exact(4)) {
                    dst.copy_from_slice(&rgba[..n]);
                }
            } else if decl.array.is_some() {
                // Whole elements only; the rest stay zero.
                let whole = v.len() / n * n;
                let k = whole.min(len);
                out[..k].copy_from_slice(&v[..k]);
            } else {
                // A scalar or vector: its first components (convert_to_vector pads with zeros).
                let k = v.len().min(len);
                out[..k].copy_from_slice(&v[..k]);
            }
            out
        }
        None => {
            let mut out = decl.unset.clone();
            out.resize(len, 0.0);
            out
        }
    };
    match decl.kind {
        UniformKind::Float => UniformValue::Float(source.iter().map(|x| *x as f32).collect()),
        UniformKind::Int => UniformValue::Int(source.iter().map(|x| x.trunc() as i32).collect()),
        UniformKind::Bool => {
            UniformValue::Int(source.iter().map(|x| i32::from(*x != 0.0)).collect())
        }
    }
}

/// The parameter named `name` of `params`, if set and not `nil`.
pub fn param<'p>(params: &'p [Param], name: &str) -> Option<&'p Param> {
    params
        .iter()
        .find(|p| &*p.name == name && p.value != ParamValue::Nil)
}

#[cfg(test)]
#[path = "programs_psv_tests.rs"]
mod psv_tests;

#[cfg(test)]
mod tests {
    #[test]
    fn synthetic_declarations_preserve_defaults_and_refuse_unknown_defaults() {
        let u = super::synthetic_uniforms(
            r#"
                shader_type canvas_item;
                uniform float threshold;
                instance uniform vec3 scale = vec3(1.0, -2.0, 3.0);
                uniform vec4 tint : source_color;
                uniform bool enabled = true;
                uniform int index = -2;
                uniform float live = 0.5;
                uniform vec2 repeat_value = vec2(0.25);
                uniform float unsupported = mystery(0.0);
                uniform float expression = 1.0 + 2.0;
                uniform float array_value[2];
                void fragment() { if (true) { COLOR.a = threshold; } }
            "#,
        );
        assert_eq!(
            u.iter().map(|u| &*u.name).collect::<Vec<_>>(),
            [
                "threshold",
                "scale",
                "tint",
                "enabled",
                "index",
                "live",
                "repeat_value"
            ]
        );
        assert_eq!(
            u.iter().map(|u| u.unset.clone()).collect::<Vec<_>>(),
            [
                vec![0.0],
                vec![1.0, -2.0, 3.0],
                vec![0.0, 0.0, 0.0, 1.0],
                vec![1.0],
                vec![-2.0],
                vec![0.5],
                vec![0.25, 0.25]
            ]
        );
        assert!(u[1].instance);
        assert_eq!(u[3].kind, super::UniformKind::Bool);
        assert_eq!(u[4].kind, super::UniformKind::Int);
    }

    use super::*;
    use crate::state::VariantType;

    #[test]
    fn without_subparticles_stubs_every_call() {
        let code = "shader_type particles;\n#define N 2\nuniform vec4 c = vec4(1.0);\n// emit_subparticle( in a comment\nfloat f(float x) { return x; }\nvoid process() {\n\tif (true) {\n\t\temit_subparticle(TRANSFORM, VELOCITY, vec4(0.0), vec4(0.0), 1u);\n\t}\n}\n";
        let out = super::without_subparticles(code).expect("a call is rewritten");
        let def = out.find("bool rs_emit_subparticle_off(").expect("the stub is defined");
        assert!(def < out.find("float f(").unwrap(), "before the first definition: {out}");
        assert!(def > out.find("uniform vec4 c").unwrap(), "after the uniforms: {out}");
        assert!(out.contains("\t\trs_emit_subparticle_off(TRANSFORM"), "the call: {out}");
        assert!(out.contains("// emit_subparticle( in a comment"), "comments untouched: {out}");
        assert_eq!(out.matches("emit_subparticle(").count(), 1, "only the comment keeps the name");
        assert!(super::without_subparticles("shader_type particles;\nvoid process() {}\n").is_none());
    }

    /// PSE: a struct first (the stub goes before it), a call in a helper, `.emit_subparticle`
    /// (a member) and an identifier that merely contains the name stay.
    #[test]
    fn without_subparticles_struct_first_and_lookalikes() {
        let code = "shader_type particles;\nuniform int m;\nstruct P {\n\tfloat a;\n};\nvoid start() {\n\tfloat my_emit_subparticle = 1.0;\n\tbool ok = emit_subparticle(TRANSFORM, VELOCITY, vec4(0.0), vec4(0.0), FLAG_EMIT_POSITION);\n}\n";
        let out = without_subparticles(code).expect("a call is rewritten");
        let def = out.find("bool rs_emit_subparticle_off(").unwrap();
        assert!(def < out.find("struct P").unwrap(), "before the struct: {out}");
        assert!(def > out.find("uniform int m;").unwrap(), "after the uniform: {out}");
        assert!(out.contains("my_emit_subparticle = 1.0"), "a longer identifier stays: {out}");
        assert!(out.contains("bool ok = rs_emit_subparticle_off(TRANSFORM"), "{out}");
    }

    fn decl(kind: UniformKind, components: u32, array: Option<u32>, unset: &[f64]) -> UniformDecl {
        UniformDecl {
            name: "u".into(),
            glsl_name: None,
            kind,
            components,
            array,
            instance: false,
            unset: unset.to_vec(),
            global: None,
        }
    }

    fn p(ty: VariantType, value: ParamValue) -> Param {
        Param {
            name: "u".into(),
            ty,
            value,
        }
    }

    #[test]
    fn host_time_reads_the_parameter_for_every_time_token() {
        let code = "shader_type canvas_item; render_mode unshaded;\n// TIME in a comment\nvoid fragment() { COLOR.r = sin(TIME * 2.0) + s.TIME; /* TIME */ float TIMES = TIME; }";
        assert_eq!(
            host_time(code),
            "shader_type canvas_item;\nuniform float rs_host_time;\n render_mode unshaded;\n// TIME in a comment\nvoid fragment() { COLOR.r = sin(rs_host_time * 2.0) + s.TIME; /* TIME */ float TIMES = rs_host_time; }"
        );
        let plain = "shader_type canvas_item; void fragment() { COLOR.a = 1.0; }";
        assert_eq!(host_time(plain), plain);
    }

    #[test]
    fn flat_varyings_sabotage_rewrites_only_varying_declarations() {
        let code = "shader_type canvas_item;\nvarying vec4 a;\nvarying smooth vec2 b;\nvarying flat int c;\nvarying\thighp float d;\nfloat varying_x;\nvoid fragment() { COLOR = a; }";
        assert_eq!(
            flat_varyings(code),
            "shader_type canvas_item;\nvarying flat vec4 a;\nvarying flat vec2 b;\nvarying flat int c;\nvarying\tflat highp float d;\nfloat varying_x;\nvoid fragment() { COLOR = a; }"
        );
        let plain = "shader_type canvas_item;\nvoid fragment() {}";
        assert_eq!(flat_varyings(plain), plain);
    }

    #[test]
    fn godot_variant_conversions() {
        // vec4 from a Color.
        let v = uniform_value(
            &decl(UniformKind::Float, 4, None, &[1.0; 4]),
            Some(&p(
                VariantType::Color,
                ParamValue::Flat(vec![0.2, 0.4, 0.2, 1.0]),
            )),
        );
        assert_eq!(v, UniformValue::Float(vec![0.2, 0.4, 0.2, 1.0]));
        // int from an int; truncation from a float.
        let d = decl(UniformKind::Int, 1, None, &[0.0]);
        assert_eq!(
            uniform_value(&d, Some(&p(VariantType::Int, ParamValue::Scalar(7.0)))),
            UniformValue::Int(vec![7])
        );
        assert_eq!(
            uniform_value(&d, Some(&p(VariantType::Float, ParamValue::Scalar(-2.7)))),
            UniformValue::Int(vec![-2])
        );
        // bool.
        assert_eq!(
            uniform_value(
                &decl(UniformKind::Bool, 1, None, &[0.0]),
                Some(&p(VariantType::Bool, ParamValue::Scalar(1.0)))
            ),
            UniformValue::Int(vec![1])
        );
        // float[4] from a short packed array: whole elements, zero-filled.
        assert_eq!(
            uniform_value(
                &decl(UniformKind::Float, 1, Some(4), &[0.0; 4]),
                Some(&p(
                    VariantType::PackedFloat32Array,
                    ParamValue::Flat(vec![0.5, 0.25, 0.75])
                ))
            ),
            UniformValue::Float(vec![0.5, 0.25, 0.75, 0.0])
        );
        // Unset and nil take the declared default.
        let d = decl(UniformKind::Float, 1, None, &[1.0]);
        assert_eq!(uniform_value(&d, None), UniformValue::Float(vec![1.0]));
        assert_eq!(
            param(&[p(VariantType::Nil, ParamValue::Nil)], "u").map(|_| ()),
            None
        );
    }

    fn alpha_of(code: &str) -> Option<(String, u8)> {
        alpha_uniform(code).map(|a| (a.name.to_string(), a.component))
    }

    /// The shapes the alpha fact recognises: the last statement of fragment() makes the alpha a
    /// uniform's value times something.
    #[test]
    fn alpha_uniform_recognises_a_final_alpha_that_is_a_uniform_multiple() {
        let head = "shader_type canvas_item;\nuniform float threshold : hint_range(0,1);\nuniform vec4 tint : source_color = vec4(1.0);\nuniform float fade = 0.5;\ninstance uniform float inst_a = 1.0;\n";
        let ok = |body: &str| alpha_of(&format!("{head}void fragment() {{\n{body}\n}}\n"));
        let t = || Some(("threshold".to_string(), 0));
        // The STS2 overlay, verbatim (the wire's whitespace-collapsed form).
        assert_eq!(
            alpha_of("shader_type canvas_item;\n\nuniform float threshold : hint_range(0,1);\n\nvoid fragment() {\n COLOR.a = threshold;\n}\n"),
            t()
        );
        assert_eq!(ok("COLOR.a = threshold;"), t());
        assert_eq!(ok("COLOR.w = 0.5 * threshold;"), t());
        assert_eq!(ok("COLOR.a *= threshold;"), t());
        assert_eq!(
            ok("COLOR.a = threshold * texture(TEXTURE, UV).a * COLOR.a * fade;"),
            t()
        );
        assert_eq!(
            ok("COLOR.a = textureLod(TEXTURE, UV, 0.0).r * threshold;"),
            t()
        );
        assert_eq!(
            ok("if (UV.x > 0.5) { COLOR.a = 1.0; } else { discard; }\nCOLOR.a = threshold;"),
            t()
        );
        assert_eq!(ok("COLOR.a = tint.a;"), Some(("tint".into(), 3)));
        assert_eq!(ok("COLOR.a = tint.g * 2.0;"), Some(("tint".into(), 1)));
        assert_eq!(ok("COLOR = tint;"), Some(("tint".into(), 3)));
        assert_eq!(ok("COLOR *= tint;"), Some(("tint".into(), 3)));
        assert_eq!(ok("COLOR = COLOR * tint;"), Some(("tint".into(), 3)));
        assert_eq!(
            ok("COLOR = texture(TEXTURE, UV) * fade;"),
            Some(("fade".into(), 0))
        );
        assert_eq!(ok("COLOR = vec4(COLOR.rgb, threshold);"), t());
        assert_eq!(
            ok("COLOR = vec4(0.2, 0.3, 0.4, fade * COLOR.a);"),
            Some(("fade".into(), 0))
        );
        assert_eq!(ok("COLOR.a = inst_a;"), Some(("inst_a".into(), 0)));
        // Comments and include markers are not code.
        assert_eq!(
            ok("// COLOR.a = 1.0;\nCOLOR.a = /* x */ threshold; // done"),
            t()
        );
        let d = alpha_uniform(&format!("{head}void fragment() {{ COLOR.a = fade; }}")).unwrap();
        assert_eq!((d.default, d.components, d.instance), (Some(0.5), 1, false));
    }

    /// Every shape the fact cannot vouch for is refused.
    #[test]
    fn alpha_uniform_refuses_what_it_cannot_prove() {
        let head = "shader_type canvas_item;\nuniform float threshold;\nuniform vec4 tint;\nuniform float arr[2];\nglobal uniform float g;\nuniform mat4 m;\n";
        let no = |body: &str| {
            let code = format!("{head}void fragment() {{\n{body}\n}}\n");
            assert_eq!(alpha_of(&code), None, "{body}");
        };
        // A sum, a difference, a quotient, a ternary, a call around it, a negation.
        no("COLOR.a = threshold + 0.1;");
        no("COLOR.a = 1.0 - threshold;");
        no("COLOR.a = threshold / 2.0;");
        no("COLOR.a = UV.x > 0.5 ? threshold : 1.0;");
        no("COLOR.a = max(threshold, 0.1);");
        no("COLOR.a = -threshold;");
        // Not the last statement, or a later write.
        no("COLOR.a = threshold;\nCOLOR.rgb = vec3(1.0);");
        no("COLOR.a = threshold;\nCOLOR = vec4(1.0);");
        // Conditional, looped, or skippable by a return.
        no("if (UV.x > 0.5) COLOR.a = threshold;");
        no("if (UV.x > 0.5) { COLOR.a = 1.0; } else COLOR.a = threshold;");
        no("for (int i = 0; i < 2; i++) COLOR.a = threshold;");
        no("if (UV.x > 0.5) { return; }\nCOLOR.a = threshold;");
        // A shadowing local.
        no("float threshold = 1.0;\nCOLOR.a = threshold;");
        no("float a = 1.0, threshold = 1.0;\nCOLOR.a = threshold;");
        // Arrays, matrices, non-float swizzles, a whole vec4 times a matrix.
        no("COLOR.a = arr[0];");
        no("COLOR = m * tint;");
        no("COLOR.a = tint.xy;");
        no("COLOR = vec4(1.0) * vec4(threshold);");
        no("COLOR.rgb = vec3(threshold);");
        // A factor not finite by construction: a local, a call, a parenthesis, a division, a
        // literal past a float's range (0 * inf is NaN, not 0).
        no("float k = 2.0;\nCOLOR.a = threshold * k;");
        no("COLOR.a = threshold * exp(UV.x * 100.0);");
        no("COLOR.a = threshold * pow(UV.x, -1.0);");
        no("COLOR.a = threshold * (1.0 / UV.x);");
        no("COLOR.a = threshold * 1e40;");
        no("vec4 c = texture(TEXTURE, UV); COLOR.a = c.a * threshold;");
        no("COLOR = vec4(vec3(1.0) / UV.x, threshold);");
        no("COLOR = vec4(exp(UV.x), 0.0, 0.0, threshold);");
        // Not a uniform at all.
        no("float k = 0.0;\nCOLOR.a = k;");
        // A preprocessor line can rename anything.
        assert_eq!(
            alpha_of("shader_type canvas_item;\n#define threshold 1.0\nuniform float t2;\nvoid fragment() { COLOR.a = t2; }"),
            None
        );
        // No fragment(), or two.
        assert_eq!(alpha_of("shader_type canvas_item;\nuniform float threshold;\nvoid vertex() { COLOR.a = threshold; }"), None);
    }

    /// The fact resolves against the program's declared uniforms: index and component.
    #[test]
    fn with_code_resolves_the_alpha_uniform_against_the_declarations() {
        let meta = r#"{"blend":"mix","lightMode":"normal","uniforms":[{"name":"fade","type":"float","components":1,"instance":false,"integer":false,"unset":[0]},{"name":"tint","type":"vec4","components":4,"instance":false,"integer":false,"unset":[1,1,1,1]}],"samplers":[]}"#;
        let info = ProgramInfo::from_meta_json(1, meta).unwrap();
        assert_eq!(info.alpha, None);
        let a = info.clone().with_code("shader_type canvas_item;\nuniform float fade;\nuniform vec4 tint;\nvoid fragment() { COLOR.a = tint.a; }");
        assert_eq!(
            a.alpha,
            Some(AlphaUniform {
                uniform: 1,
                component: 3
            })
        );
        // A uniform the metadata does not declare proves nothing.
        let b = info.with_code(
            "shader_type canvas_item;\nuniform float other;\nvoid fragment() { COLOR.a = other; }",
        );
        assert_eq!(b.alpha, None);
    }

    /// A tint shader whose vertex() only hands COLOR and UV on through varyings keeps positions;
    /// every way of reaching the position, or of hiding one, moves.
    #[test]
    fn vertex_keeps_positions_only_when_the_code_proves_it() {
        use super::vertex_keeps_positions as keeps;
        let tint = "shader_type canvas_item;\nrender_mode blend_mix;\nuniform vec4 tint : source_color = vec4(1.0);\nvarying vec4 modulate_color;\nvarying vec2 local_uv;\nvoid vertex() {\n\tmodulate_color = COLOR;\n\tlocal_uv = UV * 2.0;\n}\nvoid fragment() {\n\tCOLOR = texture(TEXTURE, UV) * modulate_color * tint;\n}\n";
        assert!(keeps(tint));
        // world_vertex_coords moves where the model matrix applies, not the result.
        assert!(keeps(&tint.replace("blend_mix", "blend_mix, world_vertex_coords")));
        // UV and COLOR written in vertex() are not positions.
        assert!(keeps("shader_type canvas_item;\nvoid vertex() { UV = vec2(1.0) - UV; COLOR.a = 0.5; }"));
        // A comment naming VERTEX is stripped, like every comment.
        assert!(keeps(&tint.replace("void vertex() {", "void vertex() { // VERTEX stays\n/* VERTEX += 1.0; */")));
        let moving = |body: &str| tint.replace("\tmodulate_color = COLOR;", body);
        assert!(!keeps(&moving("VERTEX += vec2(4.0, 0.0);")));
        assert!(!keeps(&moving("VERTEX = (MODEL_MATRIX * vec4(VERTEX, 0.0, 1.0)).xy;")));
        assert!(!keeps(&moving("modulate_color = vec4(VERTEX, 0.0, 1.0);")));
        assert!(!keeps(&moving("POINT_SIZE = 4.0;")));
        // Through a helper: any mention anywhere counts.
        assert!(!keeps(&tint.replace("void vertex() {", "void nudge(inout vec2 v) { v.x += 1.0; }\nvoid vertex() {\n\tnudge(VERTEX);")));
        assert!(!keeps(&tint.replace("blend_mix", "blend_mix, skip_vertex_transform")));
        // A preprocessor line could spell anything; a string is not code the tokens can read.
        assert!(!keeps(&format!("#define V VERTEX\n{tint}")));
        assert!(!keeps(&tint.replace("render_mode blend_mix;", "#include \"res://a.gdshaderinc\"")));
        // No vertex() (skip_vertex_transform alone, or none at all), or two.
        assert!(!keeps("shader_type canvas_item;\nvoid fragment() { COLOR = vec4(1.0); }"));
        assert!(!keeps(&format!("{tint}\nvoid vertex() {{ }}")));
        // vertex() nested in braces is not the stage function; unbalanced code proves nothing.
        assert!(!keeps("shader_type canvas_item;\nstruct S { void vertex() { } };"));
        assert!(!keeps(&format!("{tint}}}")));
        assert!(!keeps("shader_type canvas_item;\nvoid vertex() { /* open"));
    }

    /// The fact reaches ProgramInfo through with_code, and only for a program with a vertex stage.
    #[test]
    fn with_code_proves_vertex_moves_only_for_a_vertex_stage() {
        let meta = |vertex: bool| {
            format!(r#"{{"blend":"mix","lightMode":"normal","uniforms":[],"samplers":[],"vertexStage":{vertex}}}"#)
        };
        let keeps = "shader_type canvas_item;\nvarying vec4 c;\nvoid vertex() { c = COLOR; }\nvoid fragment() { COLOR = c; }";
        let info = ProgramInfo::from_meta_json(1, &meta(true)).unwrap();
        assert!(info.vertex && info.vertex_moves);
        assert!(!info.clone().with_code(keeps).vertex_moves);
        assert!(info.with_code(&keeps.replace("c = COLOR;", "c = COLOR; VERTEX.y += 1.0;")).vertex_moves);
        let plain = ProgramInfo::from_meta_json(1, &meta(false)).unwrap();
        assert!(plain.with_code(keeps).vertex_moves);
    }
}

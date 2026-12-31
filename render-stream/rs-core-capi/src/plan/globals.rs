//! `canvas2d` global shader parameters as Godot globals (render-stream.md "Canvas 2D"). Each
//! stream global that a shader reads becomes a Godot global under this receiver's private name,
//! and the shader body is rewritten to read it.
//!
//! - A shader is compiled only while every global it declares is in the stream's table, with a
//!   type that fits. Otherwise Godot's shader holds no code and its materials have no shader.
//! - A global is added when a shader first needs it, set when its value changes, and removed when
//!   the stream removes it or the session ends. At the end of an apply no compiled shader of ours
//!   names a removed global.
//! - Godot keeps one type per name. The first declared type holds while a shader compiled with it
//!   lives; after that the next shader takes the name with its own type.
//!
//! Without the grant no body is read and no operation differs.

use super::*;
use render_stream_core::apply::programs::GlobalType;
use render_stream_core::shader_globals::{self, Declaration, DeclaredType, Refusal};

/// The note of a shader whose global the stream does not list.
const MISSING: &str = "shader-global-missing";
/// The note of a shader whose declared type does not fit: the stream's value, or the type another
/// live shader declared for the same name (`Refusal::Type`'s note).
const TYPE: &str = "shader-global-type";

/// `RenderingServer.GlobalShaderParameterType`.
mod gd_type {
    pub const BOOL: u32 = 0;
    pub const BVEC2: u32 = 1;
    pub const BVEC3: u32 = 2;
    pub const BVEC4: u32 = 3;
    pub const INT: u32 = 4;
    pub const IVEC2: u32 = 5;
    pub const IVEC3: u32 = 6;
    pub const IVEC4: u32 = 7;
    pub const RECT2I: u32 = 8;
    pub const UINT: u32 = 9;
    pub const UVEC2: u32 = 10;
    pub const UVEC3: u32 = 11;
    pub const UVEC4: u32 = 12;
    pub const FLOAT: u32 = 13;
    pub const VEC2: u32 = 14;
    pub const VEC3: u32 = 15;
    pub const VEC4: u32 = 16;
    pub const COLOR: u32 = 17;
    pub const RECT2: u32 = 18;
    pub const MAT2: u32 = 19;
    pub const MAT3: u32 = 20;
    pub const MAT4: u32 = 21;
    pub const TRANSFORM_2D: u32 = 22;
    pub const TRANSFORM: u32 = 23;
    pub const SAMPLER2D: u32 = 24;
}

#[derive(Default)]
pub(super) struct Globals {
    /// This receiver instance's name prefix, kept for all its sessions.
    instance: Option<String>,
    /// The session has the grant, so bodies are read.
    granted: bool,
    /// What each shader body declares, read once per body.
    bodies: BTreeMap<Id, Body>,
    /// The shaders whose Godot code names our globals.
    holding: BTreeSet<Id>,
    /// The globals added to Godot, by stream name.
    added: BTreeMap<Box<str>, Added>,
    /// The shaders with globals that cannot be drawn, with the note and its detail.
    blocked: BTreeMap<Id, (&'static str, String)>,
    /// Shaders compiled by this apply, whose materials must bind them.
    moved: BTreeSet<Id>,
}

struct Body {
    hash: Option<Hash>,
    /// `None`: the body has no globals and is compiled as any other.
    globals: Option<Result<Declared, Refusal>>,
}

struct Declared {
    declarations: Vec<Declaration>,
    /// The body with the private names.
    rewritten: String,
    /// What Godot compiles: `rewritten` after the planner's other rewrites.
    code: String,
}

struct Added {
    declared: DeclaredType,
    godot: u32,
    sent: ParamKey,
}

impl Globals {
    pub(super) fn granted(&self) -> bool {
        self.granted
    }

    pub(super) fn set_granted(&mut self, granted: bool) {
        self.granted = granted;
        if granted && self.instance.is_none() {
            self.instance = Some(shader_globals::instance_prefix());
        }
    }

    fn private(&self, name: &str) -> String {
        let prefix = self.instance.as_deref().expect("a granted session");
        format!("{prefix}{name}")
    }

    pub(super) fn is_blocked(&self, shader: Id) -> bool {
        self.blocked.contains_key(&shader)
    }

    pub(super) fn take_moved(&mut self) -> BTreeSet<Id> {
        std::mem::take(&mut self.moved)
    }

    /// The body to compile in place of the stream's, for a shader that declares globals.
    pub(super) fn rewritten(&self, shader: Id) -> Option<String> {
        match self.bodies.get(&shader)?.globals.as_ref()? {
            Ok(d) => Some(d.rewritten.clone()),
            // Never compiled, so its text does not matter.
            Err(_) => Some(String::new()),
        }
    }

    /// Takes the final code of a shader with globals, which [`Globals::compile`] hands out when it
    /// can be drawn. Returns false for any other shader, whose code the caller sends itself.
    pub(super) fn keep(&mut self, shader: Id, code: &str) -> bool {
        match self
            .bodies
            .get_mut(&shader)
            .and_then(|b| b.globals.as_mut())
        {
            Some(Ok(d)) => {
                d.code = code.to_owned();
                true
            }
            Some(Err(_)) => true,
            None => false,
        }
    }

    /// The code to give Godot now: a drawable shader with globals that is new, changed or was
    /// blocked before.
    pub(super) fn compile(&mut self, shader: Id, changed: bool) -> Option<String> {
        if self.is_blocked(shader) {
            return None;
        }
        let Some(Ok(d)) = self.bodies.get(&shader)?.globals.as_ref() else {
            return None;
        };
        if self.holding.insert(shader) {
            self.moved.insert(shader);
        } else if !changed {
            return None;
        }
        Some(d.code.clone())
    }

    /// Keep declarations even for blocked shaders. A missing value becoming
    /// available can make the shader drawable without changing the material.
    pub(super) fn snapshot(
        &self,
        st: &ResolvedState,
        shaders: &BTreeSet<Id>,
    ) -> BTreeMap<String, Option<Param>> {
        let mut values = BTreeMap::new();
        for id in shaders {
            if let Some(Body {
                globals: Some(Ok(d)),
                ..
            }) = self.bodies.get(id)
            {
                for decl in &d.declarations {
                    values
                        .entry(decl.name.clone())
                        .or_insert_with(|| global(st, &decl.name).cloned());
                }
            }
        }
        values
    }

    /// The textures the sampler globals of `shaders` name. A body that is not read yet may declare
    /// any of them.
    pub(super) fn textures(&self, st: &ResolvedState, shaders: &BTreeSet<Id>) -> BTreeSet<Id> {
        let mut out = BTreeSet::new();
        if !self.granted {
            return out;
        }
        let texture = |p: &Param| match p.value {
            ParamValue::Tex(t) => Some(t),
            _ => None,
        };
        for id in shaders {
            let e = &st.shaders[id];
            match self.bodies.get(id).filter(|b| b.hash == e.hash) {
                Some(Body {
                    globals: Some(Ok(d)),
                    ..
                }) => out.extend(
                    d.declarations
                        .iter()
                        .filter(|x| x.ty == DeclaredType::Sampler2D)
                        .filter_map(|x| global(st, &x.name).and_then(texture)),
                ),
                None if e.uses.contains(&ShaderUse::GlobalUniform) => {
                    out.extend(st.globals.iter().filter_map(texture))
                }
                _ => {}
            }
        }
        out
    }

    /// Releases every reference a global holds to the texture with this serial, before its RID
    /// goes away or its content is replaced. The next apply binds it again.
    pub(super) fn release_texture(&mut self, serial: u64, ops: &mut OpBuf) {
        let Some(prefix) = self.instance.as_deref() else {
            return;
        };
        for (name, a) in &mut self.added {
            if a.declared == DeclaredType::Sampler2D && a.sent == ParamKey::Rid(serial) {
                let mut v = Vt::new();
                v.rid(RidRef::None);
                ops.op(Op::GlobalShaderSet, 1);
                ops.bytes(format!("{prefix}{name}").as_bytes());
                ops.bytes(&v.out);
                a.sent = ParamKey::Rid(0);
            }
        }
    }

    /// Removes every global. The materials and shaders must be freed before.
    pub(super) fn remove_all(&mut self, ops: &mut OpBuf) {
        for name in std::mem::take(&mut self.added).into_keys() {
            ops.op(Op::GlobalShaderRemove, 1);
            ops.bytes(self.private(&name).as_bytes());
        }
        self.bodies.clear();
        self.holding.clear();
        self.blocked.clear();
        self.moved.clear();
    }

    /// Which shaders with globals can be drawn with `st`'s table. Those compiled with their
    /// present body claim their names' types first, then those compiled with an older one
    /// (`changed`), then the others, each in id order. Returns the types the drawable ones declare.
    fn judge(
        &mut self,
        st: &ResolvedState,
        named: &BTreeSet<Id>,
        changed: &BTreeSet<Id>,
    ) -> BTreeMap<Box<str>, DeclaredType> {
        let mut claims: BTreeMap<Box<str>, DeclaredType> = BTreeMap::new();
        self.blocked.clear();
        let order = self
            .holding
            .difference(changed)
            .chain(changed)
            .chain(named.iter().filter(|id| !self.holding.contains(id)));
        for &id in order {
            let Some(body) = self.bodies.get(&id) else {
                continue;
            };
            // A body that did not arrive leaves the older one's record: it claims nothing.
            if !self.holding.contains(&id) && st.shaders[&id].hash != body.hash {
                continue;
            }
            let Some(globals) = body.globals.as_ref() else {
                continue;
            };
            let verdict = match globals {
                Err(refusal) => Err((refusal.note(), refusal.detail().to_string())),
                Ok(d) => d.declarations.iter().try_for_each(|x| {
                    let name = x.name.as_str();
                    let Some(p) = global(st, name) else {
                        return Err((MISSING, format!("global \"{name}\" is not listed")));
                    };
                    if godot_type(x.ty, p).is_none() {
                        return Err((
                            TYPE,
                            format!(
                                "global \"{name}\" is a {}, declared {:?}",
                                p.ty.as_str(),
                                x.ty
                            ),
                        ));
                    }
                    if claims.get(name).is_some_and(|&first| first != x.ty) {
                        return Err((
                            TYPE,
                            format!("global \"{name}\" has another type in another shader"),
                        ));
                    }
                    Ok(())
                }),
            };
            match verdict {
                Err(why) => {
                    self.blocked.insert(id, why);
                }
                Ok(()) => {
                    if let Ok(d) = globals {
                        for x in &d.declarations {
                            claims.insert(x.name.as_str().into(), x.ty);
                        }
                    }
                }
            }
        }
        claims
    }
}

/// The stream's global of this name.
pub(super) fn global<'a>(st: &'a ResolvedState, name: &str) -> Option<&'a Param> {
    st.globals.iter().find(|p| &*p.name == name)
}

/// The Godot global type that gives a shader declaring `declared` the value of `p`, or `None` when
/// the two do not fit. The wire's type keeps what the declaration cannot say, such as a colour or
/// a transform.
fn godot_type(declared: DeclaredType, p: &Param) -> Option<u32> {
    use gd_type::*;
    use GlobalType as G;
    use VariantType as V;
    let DeclaredType::Value(declared) = declared else {
        return matches!(p.ty, V::Rid | V::Nil).then_some(SAMPLER2D);
    };
    Some(match (declared, p.ty) {
        (G::Bool, V::Bool) => BOOL,
        (G::BVec2, V::Int) => BVEC2,
        (G::BVec3, V::Int) => BVEC3,
        (G::BVec4, V::Int) => BVEC4,
        (G::Int, V::Int) => INT,
        (G::UInt, V::Int) => UINT,
        (G::IVec2, V::Vector2i) => IVEC2,
        (G::UVec2, V::Vector2i) => UVEC2,
        (G::IVec3, V::Vector3i) => IVEC3,
        (G::UVec3, V::Vector3i) => UVEC3,
        (G::IVec4, V::Vector4i) => IVEC4,
        (G::IVec4, V::Rect2i) => RECT2I,
        (G::UVec4, V::Vector4i) => UVEC4,
        (G::Float, V::Float) => FLOAT,
        (G::Vec2, V::Vector2) => VEC2,
        (G::Vec3, V::Vector3) => VEC3,
        (G::Vec4, V::Vector4) => VEC4,
        (G::Vec4, V::Color) => COLOR,
        (G::Vec4, V::Rect2) => RECT2,
        (G::Mat2, V::PackedFloat32Array) => MAT2,
        (G::Mat3, V::Basis) => MAT3,
        (G::Mat3, V::Transform2d) => TRANSFORM_2D,
        (G::Mat4, V::Projection) => MAT4,
        (G::Mat4, V::Transform3d) => TRANSFORM,
        _ => return None,
    })
}

/// The wire value as Godot's setter takes it for a global of this type: the same Variant, with an
/// integer narrowed to the bits the global holds.
fn setter_value(godot: u32, p: &Param) -> Param {
    use gd_type::*;
    let mut out = p.clone();
    if let ParamValue::Scalar(x) = p.value {
        let bits = x as i64;
        out.value = ParamValue::Scalar(match godot {
            BVEC2 => (bits & 0b11) as f64,
            BVEC3 => (bits & 0b111) as f64,
            BVEC4 => (bits & 0b1111) as f64,
            INT => f64::from(bits as i32),
            UINT => f64::from(bits as u32),
            _ => x,
        });
    }
    out
}

impl Planner {
    /// Whether the session has the `canvas2d` grant.
    pub(crate) fn set_canvas2d(&mut self, granted: bool) {
        self.globals.set_granted(granted && !self.parameters_only);
    }

    /// Reads the globals of each named body that is new. Changes no RenderingServer state.
    pub(super) fn scan_globals(
        &mut self,
        st: &ResolvedState,
        payloads: &Payloads,
        named: &BTreeSet<Id>,
    ) {
        if !self.globals.granted {
            return;
        }
        for &id in named {
            let e = &st.shaders[&id];
            if self
                .globals
                .bodies
                .get(&id)
                .is_some_and(|b| b.hash == e.hash)
            {
                continue;
            }
            // A body that is not here fails the apply, or skips the shader, elsewhere.
            let code = match (e.source, e.hash) {
                (Some(ShaderSource::Payload), Some(h)) => payloads.shader(&h).ok(),
                (Some(ShaderSource::Withheld), h) => {
                    let key = h.map(|h| h.to_hex()).unwrap_or_default();
                    match payloads.library.get(&key) {
                        Some(Library::Ok(text)) => Some(text.as_str()),
                        _ => None,
                    }
                }
                _ => None,
            };
            let Some(code) = code else {
                continue;
            };
            let prefix = self.globals.instance.as_deref().expect("a granted session");
            let marked = e.uses.contains(&ShaderUse::GlobalUniform);
            let globals = match shader_globals::rewrite(code, prefix) {
                Err(refusal) => Some(Err(refusal)),
                Ok(r) if !r.globals.is_empty() => Some(Ok(Declared {
                    declarations: r.globals,
                    code: r.code.clone(),
                    rewritten: r.code,
                })),
                Ok(_) if marked => Some(Err(Refusal::Rewrite(
                    "the shader uses global uniforms and the text declares none".into(),
                ))),
                Ok(_) => None,
            };
            self.globals.bodies.insert(
                id,
                Body {
                    hash: e.hash,
                    globals,
                },
            );
        }
    }

    /// Makes Godot's globals fit the shaders that can be drawn with `st`, before any of them is
    /// compiled: releases the compiled shaders that no longer can, then removes, adds and sets.
    pub(super) fn sync_globals(
        &mut self,
        st: &ResolvedState,
        ops: &mut OpBuf,
        c: &mut Counters,
        named: &BTreeSet<Id>,
        skipped: &mut Vec<SkippedShader>,
    ) {
        if !self.globals.granted {
            return;
        }
        let shaders = &self.shaders;
        self.globals
            .bodies
            .retain(|id, _| named.contains(id) || shaders.contains_key(id));
        let bodies = &self.globals.bodies;
        // A new body without globals replaces the code, so there is nothing left to release.
        self.globals.holding.retain(|id| {
            shaders.contains_key(id) && bodies.get(id).is_some_and(|b| b.globals.is_some())
        });
        let changed: BTreeSet<Id> = self
            .globals
            .holding
            .iter()
            .copied()
            .filter(|id| self.globals.bodies[id].hash != self.shaders[id].hash)
            .collect();
        let claims = self.globals.judge(st, named, &changed);

        let release: Vec<Id> = self
            .globals
            .holding
            .iter()
            .copied()
            .filter(|&id| self.globals.is_blocked(id))
            .collect();
        for id in release {
            self.release_global_shader(id, ops, c);
        }

        let gone: Vec<Box<str>> = self
            .globals
            .added
            .iter()
            .filter(|(name, a)| {
                let declared = claims.get(*name).copied().unwrap_or(a.declared);
                global(st, name).and_then(|p| godot_type(declared, p)) != Some(a.godot)
                    || declared != a.declared
            })
            .map(|(name, _)| name.clone())
            .collect();
        for name in gone {
            self.globals.added.remove(&name);
            ops.op(Op::GlobalShaderRemove, 1);
            ops.bytes(self.globals.private(&name).as_bytes());
        }
        for (name, &declared) in &claims {
            if self.globals.added.contains_key(name) {
                continue;
            }
            let p = global(st, name).expect("a claimed global is listed");
            let godot = godot_type(declared, p).expect("a claimed type fits");
            let (value, sent) = self.param(st, &setter_value(godot, p));
            ops.op(Op::GlobalShaderAdd, 1);
            ops.bytes(self.globals.private(name).as_bytes());
            ops.u(godot);
            ops.bytes(&value.out);
            self.globals.added.insert(
                name.clone(),
                Added {
                    declared,
                    godot,
                    sent,
                },
            );
        }
        let sets: Vec<(Box<str>, Vt, ParamKey)> = self
            .globals
            .added
            .iter()
            .filter_map(|(name, a)| {
                let p = global(st, name).expect("an added global is listed");
                let (value, key) = self.param(st, &setter_value(a.godot, p));
                (key != a.sent).then(|| (name.clone(), value, key))
            })
            .collect();
        for (name, value, key) in sets {
            if !self.sab.skip_global_set {
                ops.op(Op::GlobalShaderSet, 1);
                ops.bytes(self.globals.private(&name).as_bytes());
                ops.bytes(&value.out);
            }
            self.globals.added.get_mut(&name).expect("added").sent = key;
        }

        for (&id, (reason, detail)) in &self.globals.blocked {
            if !named.contains(&id) {
                continue;
            }
            skipped.push(SkippedShader {
                id,
                hash: st.shaders[&id].hash.map(|h| h.to_hex()).unwrap_or_default(),
                reason,
                detail: detail.clone(),
            });
        }
    }

    /// Gives a compiled shader a fresh RID without code, so that it no longer names a global.
    fn release_global_shader(&mut self, id: Id, ops: &mut OpBuf, c: &mut Counters) {
        self.invalidate_process_variants(id, ops, c);
        let handle = self.handle(4);
        let entry = self
            .shaders
            .get_mut(&id)
            .expect("a compiled shader is resident");
        ops.op(Op::FreeRid, 1);
        ops.rid(RidRef::Shader(entry.handle));
        ops.op(Op::ShaderCreate, 1);
        ops.u(handle);
        entry.handle = handle;
        entry.defaults.clear();
        self.freed_by_apply += 1;
        self.created_rids += 1;
        c.shaders_freed += 1;
        c.shaders_created += 1;
        self.globals.holding.remove(&id);
    }
}

#[cfg(test)]
#[path = "globals_tests.rs"]
pub(super) mod tests;

//! Global shader parameters (render-stream.md "Canvas 2D"): one more source of a uniform, beside
//! the material and the item. The transaction's `globals` table holds the value shaders see. A
//! program that declares globals is drawn with only while each one is in the table with a type that
//! fits the declaration; otherwise its entry is the typed refusal [`SHADER_GLOBAL`], so its
//! materials draw as any other unsupported material. No value is guessed. Without the grant the
//! table is empty and no drawn program declares a global, so nothing here runs.

use super::programs::{ProgramEntry, ProgramInfo, UniformKind};
use super::Applier;
use crate::state::{Hash, Param, ParamValue, ResolvedState, VariantType};
use gsw_canvas_draw_list::UniformValue;
use std::collections::BTreeMap;

/// The refusal reason of a program whose globals the table does not supply.
pub const SHADER_GLOBAL: &str = "gsw-shader-global";

/// The type a `global uniform` is declared with in the code.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum GlobalType {
    Bool,
    BVec2,
    BVec3,
    BVec4,
    Int,
    IVec2,
    IVec3,
    IVec4,
    UInt,
    UVec2,
    UVec3,
    UVec4,
    Float,
    Vec2,
    Vec3,
    Vec4,
    Mat2,
    Mat3,
    Mat4,
}

impl GlobalType {
    pub fn parse(text: &str) -> Option<GlobalType> {
        use GlobalType::*;
        Some(match text {
            "bool" => Bool,
            "bvec2" => BVec2,
            "bvec3" => BVec3,
            "bvec4" => BVec4,
            "int" => Int,
            "ivec2" => IVec2,
            "ivec3" => IVec3,
            "ivec4" => IVec4,
            "uint" => UInt,
            "uvec2" => UVec2,
            "uvec3" => UVec3,
            "uvec4" => UVec4,
            "float" => Float,
            "vec2" => Vec2,
            "vec3" => Vec3,
            "vec4" => Vec4,
            "mat2" => Mat2,
            "mat3" => Mat3,
            "mat4" => Mat4,
            _ => return None,
        })
    }

    pub fn components(self) -> u32 {
        use GlobalType::*;
        match self {
            Bool | Int | UInt | Float => 1,
            BVec2 | IVec2 | UVec2 | Vec2 => 2,
            BVec3 | IVec3 | UVec3 | Vec3 => 3,
            BVec4 | IVec4 | UVec4 | Vec4 | Mat2 => 4,
            Mat3 => 9,
            Mat4 => 16,
        }
    }

    /// How the executor sends it: a `uint` goes as the same 32 bits.
    pub fn kind(self) -> UniformKind {
        use GlobalType::*;
        match self {
            Bool => UniformKind::Bool,
            BVec2 | BVec3 | BVec4 | Int | IVec2 | IVec3 | IVec4 | UInt | UVec2 | UVec3 | UVec4 => {
                UniformKind::Int
            }
            Float | Vec2 | Vec3 | Vec4 | Mat2 | Mat3 | Mat4 => UniformKind::Float,
        }
    }

    /// Whether the wire entry's type (render-stream.md "Canvas 2D", by the global's declared
    /// type) is one a shader may declare this way (Godot's
    /// `global_shader_uniform_type_get_shader_datatype`).
    fn fits(self, param: &Param) -> bool {
        use GlobalType as G;
        use VariantType as V;
        match self {
            G::Bool => param.ty == V::Bool,
            G::BVec2 | G::BVec3 | G::BVec4 | G::Int | G::UInt => param.ty == V::Int,
            G::IVec2 | G::UVec2 => param.ty == V::Vector2i,
            G::IVec3 | G::UVec3 => param.ty == V::Vector3i,
            G::IVec4 => matches!(param.ty, V::Vector4i | V::Rect2i),
            G::UVec4 => param.ty == V::Vector4i,
            G::Float => param.ty == V::Float,
            G::Vec2 => param.ty == V::Vector2,
            G::Vec3 => param.ty == V::Vector3,
            G::Vec4 => matches!(param.ty, V::Vector4 | V::Color | V::Rect2),
            G::Mat2 => param.ty == V::PackedFloat32Array && numbers(param).len() == 4,
            G::Mat3 => matches!(param.ty, V::Basis | V::Transform2d),
            G::Mat4 => matches!(param.ty, V::Projection | V::Transform3d),
        }
    }

    /// The GL value of a fitting entry, as `_global_shader_uniform_store_in_buffer`
    /// (drivers/gles3/storage/material_storage.cpp) lays it out and the shader reads it back:
    /// matrices column-major from the wire's Godot component order, integers as their low 32 bits,
    /// a `bvec` from the bits of its int.
    pub fn value(self, param: Option<&Param>) -> UniformValue {
        use GlobalType as G;
        let v = param.map_or(&[][..], numbers);
        let at = |k: usize| v.get(k).copied().unwrap_or(0.0);
        let n = self.components() as usize;
        let int = |x: f64| x.trunc() as i64 as i32;
        match self {
            G::Bool => UniformValue::Int(vec![i32::from(at(0) != 0.0)]),
            G::BVec2 | G::BVec3 | G::BVec4 => {
                let bits = at(0) as i64;
                UniformValue::Int((0..n).map(|k| (bits >> k) as i32 & 1).collect())
            }
            G::Int
            | G::IVec2
            | G::IVec3
            | G::IVec4
            | G::UInt
            | G::UVec2
            | G::UVec3
            | G::UVec4 => UniformValue::Int((0..n).map(|k| int(at(k))).collect()),
            G::Float | G::Vec2 | G::Vec3 | G::Vec4 | G::Mat2 => {
                UniformValue::Float((0..n).map(|k| at(k) as f32).collect())
            }
            G::Mat3 => {
                let order: [f64; 9] = match param.map(|p| p.ty) {
                    // Columns x, y and the origin.
                    Some(VariantType::Transform2d) => {
                        [at(0), at(1), 0.0, at(2), at(3), 0.0, at(4), at(5), 1.0]
                    }
                    // A Basis is carried by rows.
                    _ => [at(0), at(3), at(6), at(1), at(4), at(7), at(2), at(5), at(8)],
                };
                UniformValue::Float(order.iter().map(|x| *x as f32).collect())
            }
            G::Mat4 => {
                let order: [f64; 16] = match param.map(|p| p.ty) {
                    // The basis by rows, then the origin.
                    Some(VariantType::Transform3d) => [
                        at(0),
                        at(3),
                        at(6),
                        0.0,
                        at(1),
                        at(4),
                        at(7),
                        0.0,
                        at(2),
                        at(5),
                        at(8),
                        0.0,
                        at(9),
                        at(10),
                        at(11),
                        1.0,
                    ],
                    // A Projection is carried by columns.
                    _ => std::array::from_fn(at),
                };
                UniformValue::Float(order.iter().map(|x| *x as f32).collect())
            }
        }
    }
}

fn numbers(param: &Param) -> &[f64] {
    match &param.value {
        ParamValue::Nil | ParamValue::Tex(_) => &[],
        ParamValue::Scalar(v) => std::slice::from_ref(v),
        ParamValue::Flat(v) => v,
        ParamValue::Nested { values, .. } => values,
    }
}

impl ProgramInfo {
    /// Whether the code declares any `global uniform`, a sampler included.
    pub fn declares_globals(&self) -> bool {
        self.uniforms.iter().any(|u| u.global.is_some()) || self.samplers.iter().any(|s| s.global)
    }

    /// Whether the code declares a global among `names`.
    pub(super) fn reads_global(&self, names: &[Box<str>]) -> bool {
        !names.is_empty()
            && (self
                .uniforms
                .iter()
                .any(|u| u.global.is_some() && names.contains(&u.name))
                || self
                    .samplers
                    .iter()
                    .any(|s| s.global && names.contains(&s.name)))
    }
}

/// The entry a program with globals draws by, given the table.
pub(super) fn entry_for(info: &ProgramInfo, globals: &[Param]) -> ProgramEntry {
    // Names are matched as the program declares them. The translator refuses a global it would
    // rename (`input`), so a declared name is always the shader's own.
    let find = |name: &str| globals.iter().find(|p| &*p.name == name);
    let refused = |detail: String| ProgramEntry::Refused {
        reason: SHADER_GLOBAL,
        detail: detail.into(),
    };
    let declared = info
        .uniforms
        .iter()
        .filter_map(|u| u.global.map(|g| (&u.name, Some(g))))
        .chain(
            info.samplers
                .iter()
                .filter(|s| s.global)
                .map(|s| (&s.name, None)),
        );
    for (name, ty) in declared {
        let Some(param) = find(name) else {
            return refused(format!("global \"{name}\" is not in the table"));
        };
        let fits = match ty {
            Some(ty) => ty.fits(param),
            // A sampler global with no texture is `nil`, and draws the hint's default.
            None => matches!(param.ty, VariantType::Rid | VariantType::Nil),
        };
        if !fits {
            return refused(format!(
                "global \"{name}\" is a {}, which does not fit its declaration",
                param.ty.as_str()
            ));
        }
    }
    ProgramEntry::Ready(info.clone())
}

impl Applier {
    /// What `entry`, registered for `hash`, draws by: itself, unless its code declares globals.
    pub(super) fn entry_under_globals(&mut self, hash: Hash, entry: ProgramEntry) -> ProgramEntry {
        match entry {
            ProgramEntry::Ready(info) if info.declares_globals() => {
                let next = entry_for(&info, &self.globals);
                self.global_programs.insert(hash, info);
                next
            }
            entry => {
                self.global_programs.remove(&hash);
                entry
            }
        }
    }

    /// Bring the applied globals in line with `state`: `changed_globals` names what this apply
    /// saw change, and a program that reads one of them is judged again.
    pub(super) fn sync_globals(&mut self, state: &ResolvedState) {
        self.changed_globals.clear();
        if self.globals == state.globals {
            return;
        }
        let mut before: BTreeMap<&str, &Param> =
            self.globals.iter().map(|p| (&*p.name, p)).collect();
        let mut changed: Vec<Box<str>> = state
            .globals
            .iter()
            .filter(|p| before.remove(&*p.name) != Some(*p))
            .map(|p| p.name.clone())
            .collect();
        changed.extend(before.keys().map(|name| Box::from(*name)));
        self.globals.clone_from(&state.globals);
        for (hash, info) in &self.global_programs {
            if !info.reads_global(&changed) {
                continue;
            }
            let next = entry_for(info, &self.globals);
            if self.programs.get(hash) != Some(&next) {
                self.programs.insert(*hash, next);
                self.programs_dirty = true;
                self.programs_epoch += 1;
            }
        }
        for (hash, info) in &self.lit_registry.globals {
            if info.reads_global(&changed) {
                let next = entry_for(info, &self.globals);
                if self.lit_registry.entries.get(hash) != Some(&next) {
                    self.lit_registry.entries.insert(*hash, next);
                    self.programs_dirty = true;
                    self.programs_epoch += 1;
                }
            }
        }
        self.changed_globals = changed;
    }
}

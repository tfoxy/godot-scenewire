//! Resolved materials, shaders, and parameter values.

use super::{EntryStatus, Hash, Id, Origin, ProcessBuiltin};

wire_enum!(ShaderMode {
    CanvasItem = "canvas_item",
    Spatial = "spatial",
    Particles = "particles",
    Sky = "sky",
    Fog = "fog",
});
wire_enum!(ShaderSource { Payload = "payload", Withheld = "withheld" });
wire_enum!(BlendMode {
    Mix = "mix",
    Add = "add",
    Sub = "sub",
    Mul = "mul",
    PremulAlpha = "premul_alpha",
    Disabled = "disabled",
});
wire_enum!(LightMode { Normal = "normal", Unshaded = "unshaded", LightOnly = "light_only" });
wire_enum!(ShaderUse {
    GlobalUniform = "global_uniform",
    InstanceUniform = "instance_uniform",
    Light = "light",
    ScreenTexture = "screen_texture",
    Sdf = "sdf",
    Time = "time",
});

wire_enum!(VariantType {
    Nil = "nil",
    Bool = "bool",
    Int = "int",
    Float = "float",
    Vector2 = "vector2",
    Vector2i = "vector2i",
    Rect2 = "rect2",
    Rect2i = "rect2i",
    Vector3 = "vector3",
    Vector3i = "vector3i",
    Transform2d = "transform2d",
    Vector4 = "vector4",
    Vector4i = "vector4i",
    Plane = "plane",
    Quaternion = "quaternion",
    Aabb = "aabb",
    Basis = "basis",
    Transform3d = "transform3d",
    Projection = "projection",
    Color = "color",
    Rid = "rid",
    PackedInt32Array = "packed_int32_array",
    PackedInt64Array = "packed_int64_array",
    PackedFloat32Array = "packed_float32_array",
    PackedFloat64Array = "packed_float64_array",
    PackedVector2Array = "packed_vector2_array",
    PackedVector3Array = "packed_vector3_array",
    PackedVector4Array = "packed_vector4_array",
    PackedColorArray = "packed_color_array",
});

impl VariantType {
    /// Float64 components per element (0 for nil and rid).
    pub fn components(self) -> u32 {
        use VariantType::*;
        match self {
            Nil | Rid => 0,
            Bool | Int | Float => 1,
            Vector2 | Vector2i => 2,
            Vector3 | Vector3i => 3,
            Rect2 | Rect2i | Vector4 | Vector4i | Plane | Quaternion | Color => 4,
            Transform2d | Aabb => 6,
            Basis => 9,
            Transform3d => 12,
            Projection => 16,
            PackedInt32Array | PackedInt64Array | PackedFloat32Array | PackedFloat64Array => 1,
            PackedVector2Array => 2,
            PackedVector3Array => 3,
            PackedVector4Array | PackedColorArray => 4,
        }
    }
    pub fn is_packed(self) -> bool {
        self.as_str().starts_with("packed_")
    }
}

/// a resolved `<param>`.
#[derive(Clone, PartialEq, Debug)]
pub enum ParamValue {
    /// `"nil"`: JSON null.
    Nil,
    /// `"rid"`: `{"tex": id}`.
    Tex(Id),
    /// A non-packed type of one component: a JSON number.
    Scalar(f64),
    /// A non-packed compound type, or a one-component packed array: a flat JSON array.
    Flat(Vec<f64>),
    /// A multi-component packed array: an array of arrays of `components` numbers.
    Nested { components: u32, values: Vec<f64> },
}

#[derive(Clone, PartialEq, Debug)]
pub struct Param {
    pub name: Box<str>,
    pub ty: VariantType,
    pub value: ParamValue,
}

#[derive(Clone, PartialEq, Debug)]
pub struct Builtin {
    pub blend_mode: BlendMode,
    pub light_mode: LightMode,
    pub particles_animation: bool,
}

#[derive(Clone, PartialEq, Debug)]
pub struct DefaultTexture {
    pub name: Box<str>,
    pub index: i64,
    pub tex: Id,
}

#[derive(Clone, PartialEq, Debug)]
pub struct Shader {
    pub id: Id,
    pub origin: Origin,
    /// `Ok` or `Unsupported` (no tombstones).
    pub status: EntryStatus,
    pub reason: Option<&'static str>,
    pub version: i64,
    pub mode: Option<ShaderMode>,
    pub source: Option<ShaderSource>,
    pub hash: Option<Hash>,
    pub payload_bytes: i64,
    /// A `canvas_item_material` builtin.
    pub builtin: Option<Builtin>,
    /// /12: a `particle_process_material` builtin; never set together with
    /// `builtin`.
    pub process: Option<ProcessBuiltin>,
    pub uses: Vec<ShaderUse>,
    pub default_textures: Vec<DefaultTexture>,
}

#[derive(Clone, PartialEq, Debug)]
pub struct Material {
    pub id: Id,
    pub origin: Origin,
    pub status: EntryStatus,
    pub reason: Option<&'static str>,
    pub version: i64,
    pub shader: Option<Id>,
    pub params: Vec<Param>,
}

impl Material {
    /// PH2: `*self = src.clone()`, reusing this entry's allocations (its parameter list, each
    /// parameter's name when it is the same, and a packed value's floats): the validator's
    /// per-transaction bookkeeping copies, which a derived `clone_from` would reallocate.
    pub fn assign_from(&mut self, src: &Material) {
        self.id = src.id;
        self.origin = src.origin;
        self.status = src.status;
        self.reason = src.reason;
        self.version = src.version;
        self.shader = src.shader;
        assign_params(&mut self.params, &src.params);
    }
}

/// PH2: `*dst = src.to_vec()`, reusing `dst`'s allocations (see [`Material::assign_from`]).
pub fn assign_params(dst: &mut Vec<Param>, src: &[Param]) {
    dst.truncate(src.len());
    for (d, s) in dst.iter_mut().zip(src) {
        if d.name != s.name {
            d.name = s.name.clone();
        }
        d.ty = s.ty;
        d.value.assign_from(&s.value);
    }
    let have = dst.len();
    dst.extend_from_slice(&src[have..]);
}

impl ParamValue {
    /// PH2: `*self = src.clone()`, reusing a packed value's floats.
    pub fn assign_from(&mut self, src: &ParamValue) {
        match (&mut *self, src) {
            (ParamValue::Flat(d), ParamValue::Flat(s)) => d.clone_from(s),
            (
                ParamValue::Nested {
                    components: dc,
                    values: dv,
                },
                ParamValue::Nested {
                    components: sc,
                    values: sv,
                },
            ) => {
                *dc = *sc;
                dv.clone_from(sv);
            }
            (d, s) => *d = s.clone(),
        }
    }
}

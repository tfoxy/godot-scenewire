//! The `canvas2d` grant (render-stream.md "Canvas 2D"): how the host samples mipmapped canvas
//! textures, the root view, the maps of canvas textures and point lights.

use super::Id;

wire_enum!(LightBlend { Add = "add", Sub = "sub", Mix = "mix" });

/// An enabled point light in the resolved state, in canvas coordinates.
#[derive(Clone, Debug, PartialEq)]
pub struct Light {
    pub id: Id,
    pub canvas: Id,
    pub order: u64,
    pub blend: LightBlend,
    pub item_mask: u32,
    pub z: [i32; 2],
    pub layers: [i32; 2],
    pub texture: Id,
    pub floats: [f32; 15],
}

pub fn light_unsupported_op(reason: &str) -> Option<&'static str> {
    match reason {
        "canvas-light-directional" => Some("canvas_light_set_mode"),
        "canvas-light-shadow" => Some("canvas_light_set_shadow_enabled"),
        "canvas-light-texture" => Some("canvas_light_set_texture"),
        "canvas-light-order" => Some("viewport_attach_canvas"),
        _ => None,
    }
}

wire_enum!(MipmapBlend { Nearest = "nearest", Linear = "linear" });

/// The session's `canvas2d` object.
#[derive(Clone, Copy, PartialEq, Debug)]
pub struct Canvas2dGrant {
    pub version: u8,
    pub mipmap_blend: MipmapBlend,
    /// 1, 2, 4, 8 or 16.
    pub anisotropy: u8,
    pub mipmap_bias: f32,
}

/// A resolved 2D skeleton. The base transform precedes the bone transforms.
#[derive(Clone, Debug)]
pub struct Skeleton {
    pub id: Id,
    pub bones: usize,
    pub floats: Vec<f32>,
}

impl PartialEq for Skeleton {
    fn eq(&self, other: &Self) -> bool {
        self.id == other.id
            && self.bones == other.bones
            && self.floats.iter().map(|v| v.to_bits()).eq(other.floats.iter().map(|v| v.to_bits()))
    }
}

/// A transaction's `root_view`, with its clear colour lifted.
#[derive(Clone, Copy, PartialEq, Debug)]
pub struct RootView {
    pub canvas_cull_mask: u32,
    /// Transforms, then vertices.
    pub snap_2d: [bool; 2],
    pub clear_color: [f32; 4],
}

/// The maps of a canvas texture under the grant. `None` is the engine's default.
#[derive(Clone, Copy, Debug)]
pub struct CanvasMaps {
    pub normal: Option<Id>,
    pub specular: Option<Id>,
    /// Specular red, green, blue and shininess. The decoder lifts them from `param_f64`.
    pub specular_shininess: [f32; 4],
}

/// Equality is of what the wire carried: exact map IDs, and the shading numbers bit for bit, so
/// -0 differs from +0.
impl PartialEq for CanvasMaps {
    fn eq(&self, other: &Self) -> bool {
        self.normal == other.normal
            && self.specular == other.specular
            && self.specular_shininess.map(f32::to_bits)
                == other.specular_shininess.map(f32::to_bits)
    }
}

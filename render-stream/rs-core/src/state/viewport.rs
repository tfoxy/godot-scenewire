//! Resolved viewports and their canvas attachments.

use super::{Filter, Id, Origin, Repeat};

// render-stream.md "Non-root viewports": Godot's update and clear modes.
wire_enum!(ViewportUpdate {
    Disabled = "disabled",
    Once = "once",
    WhenVisible = "when_visible",
    WhenParentVisible = "when_parent_visible",
    Always = "always",
});
wire_enum!(ViewportClear { Always = "always", Never = "never", NextFrame = "next_frame" });
// render-stream.md "Session record".
wire_enum!(ViewportsMode { On = "on", Off = "off", Unavailable = "unavailable" });

/// /16 (render-stream.md "Non-root viewports"): one `canvases` row of a viewport entry.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct ViewportCanvas {
    pub canvas: Id,
    pub layer: i64,
    pub sublayer: i64,
}

/// /16 (render-stream.md "Non-root viewports"): one resolved non-root viewport, the entry's
/// JSON fields in wire order (without `f`) plus its `viewport_f32` floats.
#[derive(Clone, PartialEq, Debug)]
pub struct ViewportSurface {
    pub id: Id,
    pub origin: Origin,
    /// `None` is null (out of the tree), `Some(0)` the root viewport, else a viewport id.
    pub parent: Option<Id>,
    pub active: bool,
    pub active_seq: i64,
    pub size: [i64; 2],
    pub transparent: bool,
    pub update: ViewportUpdate,
    pub once_seq: i64,
    pub clear: ViewportClear,
    pub clear_seq: i64,
    pub disable_2d: bool,
    pub renders_3d: bool,
    pub hdr_2d: bool,
    /// Godot's `MSAA` enum, 0..=3.
    pub msaa_2d: u8,
    pub canvas_cull_mask: u32,
    pub default_texture_filter: Filter,
    pub default_texture_repeat: Repeat,
    /// `[transforms, vertices]`.
    pub snap_2d: [bool; 2],
    pub canvases: Vec<ViewportCanvas>,
    /// The viewport's global canvas transform (`canvas_f32`'s layout).
    pub global_xform: [f32; 6],
    /// One transform per `canvases` row, in row order.
    pub canvas_xforms: Vec<[f32; 6]>,
}

impl ViewportSurface {
    /// Bitwise equality of the floats.
    pub fn floats_bits_eq(&self, o: &ViewportSurface) -> bool {
        let b = |x: &[f32], y: &[f32]| {
            x.len() == y.len() && x.iter().zip(y).all(|(a, b)| a.to_bits() == b.to_bits())
        };
        b(&self.global_xform, &o.global_xform)
            && self.canvas_xforms.len() == o.canvas_xforms.len()
            && self.canvas_xforms.iter().zip(&o.canvas_xforms).all(|(x, y)| b(x, y))
    }
}

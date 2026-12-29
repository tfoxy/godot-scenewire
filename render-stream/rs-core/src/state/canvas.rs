//! Resolved canvases, items, and their draw commands.

use super::{Filter, Id, Origin, Param, Repeat};

wire_enum!(ParentKind { Canvas = "canvas", Item = "item" });

// render-stream.md "Canvases and items": RS `CanvasGroupMode` 1, 2, 3 (0, disabled, is a null `canvas_group`).
wire_enum!(CanvasGroupMode {
    ClipOnly = "clip_only",
    ClipAndDraw = "clip_and_draw",
    Transparent = "transparent",
});

wire_enum!(Axis { Stretch = "stretch", Tile = "tile", TileFit = "tile_fit" });

wire_enum!(UnsupportedCmdReason {
    UnsupportedOp = "unsupported-op",
    UnknownTexture = "unknown-texture",
    CanvasTextureHeadless = "canvas-texture-headless",
    UnknownMesh = "unknown-mesh",
    SkinnedGeometry = "skinned-geometry",
    // legal at /11 only.
    UnknownMultimesh = "unknown-multimesh",
    // render-stream.md "Particles": legal at /12 only.
    UnknownParticles = "unknown-particles",
});

/// `[x, y]` pairs, `[r, g, b, a]` quads or ints, as a span of a [`Commands`] arena.
#[derive(Clone, Copy, PartialEq, Eq, Debug, Default)]
pub struct Span {
    /// Index of the first FLOAT (or int) in the arena, not of the first element.
    pub start: u32,
    /// Number of elements (pairs for points/uvs, quads for colours, ints for indices).
    pub len: u32,
}

/// One resolved command. Variable-length
/// data lives in the owning [`Commands`] arenas and is addressed by [`Span`].
#[derive(Clone, PartialEq, Debug)]
pub enum Command {
    Rect {
        aa: bool,
        rect: [f32; 4],
        color: [f32; 4],
    },
    TextureRect {
        tex: Option<Id>,
        tile: bool,
        transpose: bool,
        rect: [f32; 4],
        modulate: [f32; 4],
    },
    TextureRectRegion {
        tex: Option<Id>,
        transpose: bool,
        clip_uv: bool,
        rect: [f32; 4],
        src: [f32; 4],
        modulate: [f32; 4],
    },
    MsdfTextureRectRegion {
        tex: Option<Id>,
        outline: i64,
        rect: [f32; 4],
        src: [f32; 4],
        modulate: [f32; 4],
        px_range: f32,
        scale: f32,
    },
    Line {
        aa: bool,
        from: [f32; 2],
        to: [f32; 2],
        colour: [f32; 4],
        width: f32,
    },
    /// `points`: pairs in `f32s`; `colors`: quads in `f32s`.
    Polyline {
        aa: bool,
        width: f32,
        points: Span,
        colors: Span,
    },
    Multiline {
        aa: bool,
        width: f32,
        points: Span,
        colors: Span,
    },
    Circle {
        aa: bool,
        position: [f32; 2],
        radius: f32,
        colour: [f32; 4],
    },
    Primitive {
        tex: Option<Id>,
        points: Span,
        colors: Span,
        uvs: Span,
    },
    Polygon {
        tex: Option<Id>,
        points: Span,
        colors: Span,
        uvs: Span,
    },
    /// `indices`: ints in `i32s`.
    TriangleArray {
        tex: Option<Id>,
        count: i64,
        points: Span,
        colors: Span,
        uvs: Span,
        indices: Span,
    },
    NinePatch {
        tex: Option<Id>,
        rect: [f32; 4],
        source: [f32; 4],
        margins: [f32; 4],
        x_axis: Axis,
        y_axis: Axis,
        draw_center: bool,
        modulate: [f32; 4],
    },
    Mesh {
        mesh: Id,
        tex: Option<Id>,
        transform: [f32; 6],
        modulate: [f32; 4],
    },
    SetTransform {
        transform: [f32; 6],
    },
    ClipIgnore {
        ignore: bool,
    },
    /// /11: no floats, so no `f`.
    Multimesh {
        multimesh: Id,
        tex: Option<Id>,
    },
    /// /12 (render-stream.md "Particles"): no floats, so no `f`.
    Particles {
        particles: Id,
        tex: Option<Id>,
    },
    Unsupported {
        name: Box<str>,
        reason: UnsupportedCmdReason,
    },
}

impl Command {
    /// The wire op spelling (`add_rect`, ..., `unsupported`).
    pub fn op(&self) -> &'static str {
        match self {
            Command::Rect { .. } => "add_rect",
            Command::TextureRect { .. } => "add_texture_rect",
            Command::TextureRectRegion { .. } => "add_texture_rect_region",
            Command::MsdfTextureRectRegion { .. } => "add_msdf_texture_rect_region",
            Command::Line { .. } => "add_line",
            Command::Polyline { .. } => "add_polyline",
            Command::Multiline { .. } => "add_multiline",
            Command::Circle { .. } => "add_circle",
            Command::Primitive { .. } => "add_primitive",
            Command::Polygon { .. } => "add_polygon",
            Command::TriangleArray { .. } => "add_triangle_array",
            Command::NinePatch { .. } => "add_nine_patch",
            Command::Mesh { .. } => "add_mesh",
            Command::SetTransform { .. } => "add_set_transform",
            Command::ClipIgnore { .. } => "add_clip_ignore",
            Command::Multimesh { .. } => "add_multimesh",
            Command::Particles { .. } => "add_particles",
            Command::Unsupported { .. } => "unsupported",
        }
    }
    /// The command's `tex`, for every tex-bearing op.
    pub fn tex(&self) -> Option<Id> {
        match self {
            Command::TextureRect { tex, .. }
            | Command::TextureRectRegion { tex, .. }
            | Command::MsdfTextureRectRegion { tex, .. }
            | Command::Primitive { tex, .. }
            | Command::Polygon { tex, .. }
            | Command::TriangleArray { tex, .. }
            | Command::NinePatch { tex, .. }
            | Command::Mesh { tex, .. }
            | Command::Multimesh { tex, .. }
            | Command::Particles { tex, .. } => *tex,
            _ => None,
        }
    }
}

/// An item's command list with its variable-length data.
#[derive(Clone, PartialEq, Debug, Default)]
pub struct Commands {
    pub list: Vec<Command>,
    pub f32s: Vec<f32>,
    pub i32s: Vec<i32>,
}

impl Commands {
    pub fn pairs(&self, span: Span) -> &[f32] {
        &self.f32s[span.start as usize..span.start as usize + 2 * span.len as usize]
    }
    pub fn quads(&self, span: Span) -> &[f32] {
        &self.f32s[span.start as usize..span.start as usize + 4 * span.len as usize]
    }
    pub fn ints(&self, span: Span) -> &[i32] {
        &self.i32s[span.start as usize..span.start as usize + span.len as usize]
    }
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct Parent {
    pub kind: ParentKind,
    pub id: Id,
}

#[derive(Clone, PartialEq, Debug)]
pub struct Canvas {
    pub id: Id,
    pub origin: Origin,
    /// `role: "root"` (else null).
    pub root: bool,
    pub attached: bool,
    /// /6 only (0 before).
    pub layer: i64,
    pub sublayer: i64,
    pub items: Vec<Id>,
    pub xform: [f32; 6],
    /// /5 and later (white before).
    pub modulate: [f32; 4],
}

#[derive(Clone, PartialEq, Debug)]
pub struct Item {
    pub id: Id,
    pub origin: Origin,
    pub parent: Option<Parent>,
    pub children: Vec<Id>,
    pub visible: bool,
    pub draw_index: i64,
    pub z_index: i64,
    pub z_relative: bool,
    pub behind: bool,
    pub clip: bool,
    pub custom_rect: bool,
    pub visibility_layer: u32,
    pub texture_filter: Filter,
    pub texture_repeat: Repeat,
    /// /5 and later.
    pub material: Option<Id>,
    pub use_parent_material: bool,
    pub instance_params: Vec<Param>,
    /// /10 only (render-stream.md "Canvases and items"): `None` is `CANVAS_GROUP_MODE_DISABLED`.
    pub canvas_group: Option<CanvasGroup>,
    /// /10 only: the `canvas_item_set_copy_to_backbuffer` rect (x, y, w, h) while enabled.
    pub copy_to_backbuffer: Option<[f32; 4]>,
    /// UIT, /11 only: the item made
    /// `canvas_item_set_use_identity_transform(true)`: it draws with its canvas's transform alone,
    /// while its children keep the composed one.
    pub use_identity_transform: bool,
    pub skeleton: Option<Id>,
    pub light_mask: u32,
    pub content_version: i64,
    pub xform: [f32; 6],
    pub modulate: [f32; 4],
    pub self_modulate: [f32; 4],
    pub custom_rect_rect: [f32; 4],
    pub commands: Commands,
}

/// An item's `canvas_item_set_canvas_group_mode` state, in the setter's argument order
///.
#[derive(Clone, Copy, PartialEq, Debug)]
pub struct CanvasGroup {
    pub mode: CanvasGroupMode,
    pub clear_margin: f32,
    pub fit_empty: bool,
    pub fit_margin: f32,
    pub blur_mipmaps: bool,
}

impl CanvasGroup {
    /// RS's `CanvasGroupMode` value (1, 2 or 3).
    pub fn mode_value(&self) -> i64 {
        match self.mode {
            CanvasGroupMode::ClipOnly => 1,
            CanvasGroupMode::ClipAndDraw => 2,
            CanvasGroupMode::Transparent => 3,
        }
    }
}

//! `gsw-canvas-draw-list`: a packed, generic Godot `CanvasItem` draw list.
//!
//! A producer owns one [`DrawList`] and refills it frame to frame; an executor borrows it for one
//! `execute` call and uploads only what the dirty ranges name. Everything is little-endian POD in
//! struct-of-arrays form, so a wasm executor hands each array to WebGL as one typed-array view of
//! linear memory with no copy, and a native consumer (a test, the `PDL1` dump) reads the same bytes.
//!
//! The model is Godot's 2D renderer after culling:
//! - [`Item`]: the final transform (canvas × item, 2×3) and the composed straight modulate of one
//!   canvas item. An executor keeps items in a float data texture and the vertex shader fetches its
//!   item's row, so a transform-only change moves one 48-byte row and no vertex.
//! - [`Vertex`]: an item-local position, a normalized uv, a STRAIGHT colour and the item index.
//! - indices: `u32`, in final paint order.
//! - [`Draw`]: an index range plus the state it needs (texture, sampler, blend, program, scissor,
//!   and a multi-channel signed distance field's parameters). Draws are in final paint order. An
//!   executor may merge ADJACENT draws whose state is equal and whose index ranges touch, never
//!   reorder them; an untextured draw's texture and sampler count as equal to anything
//!   ([`DRAW_UNTEXTURED`]).
//! - [`TextureOp`]s beside the list: uploads of straight RGBA8 pixels (or of
//!   block-compressed level-0 bytes, [`CompressedFormat`]) and frees. An upload's bytes are either
//!   copied into the list's byte arena or shared with the producer by reference
//!   ([`TextureBytes`]), so a frame that uploads a large texture set needs no second copy of it.
//! - [`Binding`]s: item-space programs (Godot's custom `canvas_item` shaders, registered with the
//!   executor beside the list) with their uniform values, named by a draw's `program`.
//!
//! The colour contract (the TypeScript executor, `packages/canvas/src/executor-webgl.ts`, is the
//! specification of record): textures are stored straight and premultiplied after filtering;
//! vertex colours are interpolated straight and premultiplied per fragment; the item modulate is
//! premultiplied and multiplied last (`texel * colour * modulate`), and every blend but
//! [`Blend::PremulAlpha`] composites premultiplied colour. A `PremulAlpha` draw uses the texel and
//! the vertex colour as given and the modulate straight (Godot's `BLEND_MODE_PREMULT_ALPHA`).
//!
//! No render-stream concept (wire ids, sessions, records) belongs here.

pub mod integer_hash;
pub mod policy;
pub use policy::{DamagePreset, ExecCaps, RenderPolicy, ShaderTime};

use bytemuck::{Pod, Zeroable};

/// One canvas item's per-frame state: 48 bytes, three RGBA32F texels in an executor's data
/// texture (`xform[0..4]`, `xform[4..6] ++ modulate[0..2]`, `modulate[2..4] ++ flags ++ reserved`).
#[repr(C)]
#[derive(Clone, Copy, PartialEq, Debug, Default, Pod, Zeroable)]
pub struct Item {
    /// Godot `Transform2D` columns: `x.x, x.y, y.x, y.y, origin.x, origin.y`.
    pub xform: [f32; 6],
    /// Straight RGBA: the modulate composed down the tree, `self_modulate` last, times the canvas
    /// modulate.
    pub modulate: [f32; 4],
    /// Executor-visible item flags ([`ITEM_UNTEXTURED`]); an executor reads the word through its
    /// float texel's bits, so every defined flag keeps the word a normal (never denormal) float.
    pub flags: u32,
    pub reserved: u32,
}

/// One vertex: 36 bytes.
#[repr(C)]
#[derive(Clone, Copy, PartialEq, Debug, Default, Pod, Zeroable)]
pub struct Vertex {
    /// Item-local position (the item's draw transform applied, its item transform not).
    pub pos: [f32; 2],
    /// Normalized texture coordinate.
    pub uv: [f32; 2],
    /// Straight RGBA.
    pub color: [f32; 4],
    /// Index into [`DrawList::items`].
    pub item: u32,
}

/// One draw: an index range in paint order and its state. 52 bytes.
#[repr(C)]
#[derive(Clone, Copy, PartialEq, Debug, Default, Pod, Zeroable)]
pub struct Draw {
    pub first_index: u32,
    pub index_count: u32,
    /// Texture id; [`WHITE_TEXTURE`] is the 1×1 white texel every executor provides.
    pub texture: u32,
    /// [`Sampler`] bits.
    pub sampler: u32,
    /// [`Blend`] as u32.
    pub blend: u32,
    /// [`BUILTIN_PROGRAM`], or a 1-based index into [`DrawList::bindings`]: an item-space program
    /// with its uniform values (Godot's `ShaderMaterial`).
    pub program: u32,
    /// Integer scissor `[x, y, w, h]` in target pixels, top-left origin; meaningful only when
    /// `flags & DRAW_SCISSOR`.
    pub scissor: [i32; 4],
    pub flags: u32,
    /// `[px_range, outline]` of a [`DRAW_MSDF`] draw, as Godot's GLES3 renderer stores them per
    /// instance (rasterizer_canvas_gles3.cpp:999-1004): the field's distance range in texels and
    /// the outline thickness in texels (`outline_size / scale / 4`, renderer_canvas_cull.cpp:1574).
    /// Zero, and ignored, without the flag.
    pub msdf: [f32; 2],
}

pub const WHITE_TEXTURE: u32 = 0;
pub const BUILTIN_PROGRAM: u32 = 0;
/// [`Draw::flags`]: the draw is scissored.
pub const DRAW_SCISSOR: u32 = 1;
/// [`Draw::flags`]: the texture is a multi-channel signed distance field and the draw computes
/// its coverage the way Godot 4.5.1's `canvas.glsl` does for `INSTANCE_FLAGS_USE_MSDF`
/// (drivers/gles3/shaders/canvas.glsl:562-618): the median of the RGB distances (the alpha
/// channel's true distance bounds an outline), scaled to screen pixels by `px_range` over the
/// texture size times `1 / fwidth(uv)`. The texel is not multiplied in: the colour is the vertex
/// colour and the modulate, with the coverage multiplied into alpha. [`Draw::msdf`] holds the
/// parameters.
pub const DRAW_MSDF: u32 = 2;
/// [`Draw::flags`]: an untextured draw. Its `texture` is [`WHITE_TEXTURE`], its `program`
/// [`BUILTIN_PROGRAM`], it is not [`DRAW_MSDF`], and its item's row carries [`ITEM_UNTEXTURED`],
/// so the builtin program colours its fragments as the white texel would (`texel = 1`) whatever
/// texture is bound. Its texture and sampler therefore never end a run: it merges with a textured
/// neighbour of otherwise equal state ([`mergeable`], [`merged`]).
pub const DRAW_UNTEXTURED: u32 = 4;

/// [`Draw::flags`]: before this draw the executor runs, in order, every
/// [`DrawList::screen_ops`] entry whose `before` is this draw's index: the back-buffer copies,
/// clears and mip chains Godot 4.5.1's GLES3 canvas renderer makes between two items
/// (rasterizer_canvas_gles3.cpp:409-540). A producer sets it on the first non-empty draw after the
/// operations' point; a flagged draw always starts a call ([`mergeable`]).
pub const DRAW_SCREEN_OPS: u32 = 8;
/// [`Draw::flags`]: the draw goes into the back buffer instead of the target, blended as GLES3
/// blends into it (`canvas_begin(.., p_to_backbuffer)`: a transparent target, whatever
/// [`Target::opaque`] says), as the items of an open canvas group are drawn. A
/// [`SCREEN_TEXTURE`] sampled by such a draw reads the white texel (canvas_begin binds white there).
pub const DRAW_TO_BACK_BUFFER: u32 = 16;
/// [`Draw::flags`]: a [`BUILTIN_PROGRAM`] draw that runs Godot's default clip-children shader
/// (rasterizer_canvas_gles3.cpp:2873-2883: `render_mode unshaded`, `COLOR.rgb` replaced by the back
/// buffer at `SCREEN_UV`, level 0), the program of a `clip_children` group owner.
pub const DRAW_GROUP_CLIP: u32 = 32;
/// [`Draw::flags`]: a [`BUILTIN_PROGRAM`] draw that runs Godot's default `CanvasGroup` shader
/// (rasterizer_canvas_gles3.cpp:2844-2860: unshaded, `COLOR *=` the un-premultiplied back buffer at
/// `SCREEN_UV`, level 0).
pub const DRAW_GROUP_COMPOSITE: u32 = 64;
/// [`Draw::flags`]: an instanced draw, Godot's `TYPE_MULTIMESH` (rasterizer_canvas_gles3.cpp
/// :1386-1530). [`DrawList::instanced`] names its instance range in [`DrawList::instances`]; the
/// executor draws the index range once per instance, each instance's [`Instance`] composed into
/// the vertex stage as canvas.glsl's `USE_INSTANCING` does: `MODEL_MATRIX = item × instance`, the
/// colour times the instance colour, `INSTANCE_CUSTOM` the instance's custom data. Such a draw
/// never merges with a neighbour ([`mergeable`]). A draw without the flag sees the identity
/// instance (identity transform, white, zero custom), so its arithmetic is unchanged.
pub const DRAW_INSTANCED: u32 = 128;

/// Census-only bitmap glyph identity. Producers leave this off on normal paths;
/// it carries no new executor behaviour.
pub const DRAW_TEXT_GLYPH: u32 = 256;
/// [`Draw::flags`]: the draw samples levels below level 0 ([`Sampler::MIPMAP`]), through its own
/// texture or a sampler of its program. It joins a draw of equal state, the mark included, but the
/// four-slot batcher ([`plan`]) leaves it out: that batcher samples inside branches, where the
/// level of a texture is undefined. It covers nothing: an opacity proof holds for level 0 alone.
pub const DRAW_LOWER_LEVELS: u32 = 512;
/// A light-only material has no unlit contribution. Skip the draw unless its lit
/// program is ready and its item has lights.
pub const DRAW_LIGHT_ONLY: u32 = 1024;

/// One instance of a [`DRAW_INSTANCED`] draw: 64 bytes, Godot's `MULTIMESH_TRANSFORM_2D` instance
/// as its GLES3 storage hands it to `canvas.glsl` (`instance_xform0`, `instance_xform1`, then the
/// colour and custom data unpacked).
#[repr(C)]
#[derive(Clone, Copy, PartialEq, Debug, Default, Pod, Zeroable)]
pub struct Instance {
    /// The instance transform's two rows, `[x.x, y.x, 0, origin.x, x.y, y.y, 0, origin.y]`
    /// (Godot's buffer layout), applied to the item-local vertex before the item transform.
    pub xform: [f32; 8],
    /// Straight RGBA multiplied into the vertex colour (white when the multimesh has none).
    pub color: [f32; 4],
    /// `INSTANCE_CUSTOM` (zero when the multimesh has none).
    pub custom: [f32; 4],
}

impl Instance {
    /// The instance every non-instanced draw sees.
    pub const IDENTITY: Instance = Instance {
        xform: [1.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0],
        color: [1.0; 4],
        custom: [0.0; 4],
    };
}

/// The instance range of one [`DRAW_INSTANCED`] draw. Part of the draw table, like
/// [`ScreenOp`]: a producer rewrites it with the draws, ascending by `draw`, one per flagged draw.
#[derive(Clone, Copy, PartialEq, Eq, Debug, Default)]
pub struct InstancedDraw {
    /// The index in [`DrawList::draws`] of the flagged draw.
    pub draw: u32,
    /// First instance in [`DrawList::instances`].
    pub first: u32,
    /// Instances drawn (0 draws nothing).
    pub count: u32,
}

/// An instance range produced by transform feedback. The serial covers both
/// simulation and copy parameters. The draw transform belongs to this range.
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct ParticleRange {
    pub emitter: u32,
    pub count: u32,
    pub serial: u64,
    pub transform: Option<[f32; 6]>,
    pub half: bool,
}

impl ParticleRange {
    /// The GPU owns the bytes. Hash all inputs to their copy instead.
    pub(crate) fn stamp(self) -> [u32; 12] {
        let mut words = [
            self.emitter,
            self.count,
            self.serial as u32,
            (self.serial >> 32) as u32,
            self.half as u32,
            self.transform.is_some() as u32,
            0,
            0,
            0,
            0,
            0,
            0,
        ];
        if let Some(t) = self.transform {
            words[6..].copy_from_slice(&t.map(f32::to_bits));
        }
        words
    }
}

/// What a [`ScreenOp`] does to the executor's back buffer (Godot's render-target back buffer).
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum ScreenOpKind {
    /// `render_target_copy_to_back_buffer(region, mipmaps)` (texture_storage.cpp:3201-3236): the
    /// target's `region` into the back buffer's level 0, then, with `mipmaps`, the region's
    /// gaussian mip chain.
    Copy,
    /// `render_target_clear_back_buffer(Rect2i(), (0, 0, 0, 0))`: the whole level 0 to
    /// transparent black (`region` is ignored).
    Clear,
    /// `render_target_gen_back_buffer_mipmaps(region)`: the region's gaussian mip chain of what
    /// level 0 holds (copy_effects.cpp:240-310).
    Mipmaps,
}

/// One back-buffer operation between two draws (screen copies are ones too).
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct ScreenOp {
    /// The index in [`DrawList::draws`] of the draw it precedes (flagged [`DRAW_SCREEN_OPS`]).
    pub before: u32,
    pub kind: ScreenOpKind,
    /// `[x, y, w, h]` in target pixels, top-left origin, already intersected with the target
    /// (GLES3's `Rect2i(Size2i(), rt->size).intersection(..)`). An empty one does nothing to the
    /// pixels, as GLES3 returns early.
    pub region: [i32; 4],
    /// [`ScreenOpKind::Copy`]: build the region's mip chain after the copy.
    pub mipmaps: bool,
    /// Whether draws after this operation sample the whole mip chain or level 0 only: GLES3's
    /// `GL_TEXTURE_MAX_LEVEL`, which `canvas_begin` sets from `material_screen_texture_mipmaps_cached`.
    pub sample_mips: bool,
}

/// [`SamplerUniform::texture`]: the executor's screen texture (the back buffer as the last
/// [`ScreenOp`] left it), sampled as GLES3 samples its back buffer whatever the shader's hints say:
/// linear, linear-mipmap-linear, clamped. The sampler bits are ignored.
pub const SCREEN_TEXTURE: u32 = u32::MAX;
/// [`SamplerUniform::texture`]: Godot 4.5.1's GLES3 default textures, which it binds to a
/// `sampler2D` the material leaves unset, by the sampler's hint (material_storage.cpp:928-953):
/// `hint_default_black` (0,0,0,1), `hint_default_transparent` (0,0,0,0), `hint_normal` /
/// `hint_roughness_normal` (0.5,0.5,1,1) stored as RGBA8 (127,127,255,255), `hint_anisotropy`
/// (1,0.5,1,1) as (255,127,255,255) (texture_storage.cpp:66-155). Every other hint takes
/// [`WHITE_TEXTURE`]. Each is a single colour, so the executor's sampler choice cannot change
/// what it samples.
pub const BLACK_TEXTURE: u32 = u32::MAX - 1;
pub const TRANSPARENT_TEXTURE: u32 = u32::MAX - 2;
pub const NORMAL_TEXTURE: u32 = u32::MAX - 3;
pub const ANISOTROPY_TEXTURE: u32 = u32::MAX - 4;

/// The RGBA8 texel of a default-texture id ([`WHITE_TEXTURE`] and the four above), else `None`.
pub fn default_texture_texel(id: u32) -> Option<[u8; 4]> {
    match id {
        WHITE_TEXTURE => Some([255, 255, 255, 255]),
        BLACK_TEXTURE => Some([0, 0, 0, 255]),
        TRANSPARENT_TEXTURE => Some([0, 0, 0, 0]),
        NORMAL_TEXTURE => Some([127, 127, 255, 255]),
        ANISOTROPY_TEXTURE => Some([255, 127, 255, 255]),
        _ => None,
    }
}

/// [`Item::flags`]: every fragment the builtin program draws for this item takes the white
/// texel's value (`texel = 1`) instead of sampling the bound texture. Bit 30: the flags word reads
/// as the normal float 2.0 through a float texel. A producer sets it only on items whose every draw
/// is white, and marks those draws [`DRAW_UNTEXTURED`].
pub const ITEM_UNTEXTURED: u32 = 1 << 30;

/// Sampler bits.
pub struct Sampler;
impl Sampler {
    /// Linear filtering (else nearest).
    pub const LINEAR: u32 = 1;
    /// Wrap mode in bits 1..3: 0 clamp, 1 repeat, 2 mirror.
    pub const WRAP_SHIFT: u32 = 1;
    pub const WRAP_MASK: u32 = 3 << 1;
    pub const CLAMP: u32 = 0;
    pub const REPEAT: u32 = 1 << 1;
    pub const MIRROR: u32 = 2 << 1;
    /// Sample the levels below level 0 too ([`TextureOp::UploadLevels`]); [`Self::LINEAR`] stays
    /// the filter within a level. A producer sets it only for a texture that has such levels;
    /// until they are uploaded the draw shows level 0.
    pub const MIPMAP: u32 = 1 << 3;
    /// With [`Self::MIPMAP`]: blend the two nearest levels (else take the nearest one).
    pub const MIPMAP_LINEAR: u32 = 1 << 4;
    /// With [`Self::MIPMAP`]: log2 of the anisotropy in bits 5..8, 0 for none. An executor takes
    /// the smaller of it and the device's limit, and none without the extension.
    pub const ANISOTROPY_SHIFT: u32 = 5;
    pub const ANISOTROPY_MASK: u32 = 7 << 5;
    /// Every bit that concerns the levels below level 0.
    pub const LEVELS: u32 = Self::MIPMAP | Self::MIPMAP_LINEAR | Self::ANISOTROPY_MASK;
}

/// Godot `CanvasItemMaterial.BlendMode`.
#[repr(u32)]
#[derive(Clone, Copy, PartialEq, Eq, Debug, Hash)]
pub enum Blend {
    Mix = 0,
    Add = 1,
    Sub = 2,
    Mul = 3,
    PremulAlpha = 4,
    Disabled = 5,
}

impl Blend {
    pub fn from_u32(v: u32) -> Option<Blend> {
        Some(match v {
            0 => Blend::Mix,
            1 => Blend::Add,
            2 => Blend::Sub,
            3 => Blend::Mul,
            4 => Blend::PremulAlpha,
            5 => Blend::Disabled,
            _ => return None,
        })
    }
}

/// The offscreen target an executor draws into before it blits to the canvas.
#[repr(u32)]
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Format {
    /// Godot's non-transparent 2D render target (`GL_RGB10_A2`). Shots read it back as
    /// RGBA/UNSIGNED_BYTE, `round(v·255/1023)`.
    Rgb10A2 = 0,
    Rgba8 = 1,
}

#[derive(Clone, Copy, PartialEq, Debug)]
pub struct Target {
    pub width: u32,
    pub height: u32,
    pub format: Format,
    /// Straight RGBA clear colour.
    pub clear: [f32; 4],
    /// Draw as Godot's GLES3 canvas renderer draws into a NON-transparent render target (the root
    /// viewport, `transparent_render_target == false`; rasterizer_canvas_gles3.cpp:742-798):
    /// every blend keeps the destination's alpha (`GL_ZERO, GL_ONE`), [`Blend::Mul`] multiplies
    /// the destination by the STRAIGHT source colour, and [`Blend::Disabled`] writes the straight
    /// source. `false` (the default) is the premultiplied transparent-canvas contract of
    /// `executor-webgl.ts`.
    pub opaque: bool,
    /// Which target the list draws into: [`ROOT_SURFACE`] (0) the target the executor blits to
    /// the canvas, any other value an offscreen surface (a Godot non-root viewport's render
    /// target) that draws sample through [`TextureOp::Surface`] aliases.
    pub surface: u32,
}

/// [`Target::surface`] of the list an executor blits to the canvas.
pub const ROOT_SURFACE: u32 = 0;

impl Default for Target {
    fn default() -> Self {
        Target {
            width: 1,
            height: 1,
            format: Format::Rgb10A2,
            clear: [0.0, 0.0, 0.0, 1.0],
            opaque: false,
            surface: ROOT_SURFACE,
        }
    }
}

/// Whether a draw with `blend` into a target premultiplies its colour in the shader (the blend
/// unit then takes it with `GL_ONE`). Godot's arithmetic is straight colour with `GL_SRC_ALPHA`
/// for mix/add/sub, which is equal; `premul_alpha` is premultiplied by the content itself; on an
/// [`Target::opaque`] target `mul` and `disabled` take the straight colour as Godot does.
pub fn premultiplies(blend: Blend, opaque: bool) -> bool {
    match blend {
        Blend::PremulAlpha => false,
        Blend::Mul | Blend::Disabled => !opaque,
        Blend::Mix | Blend::Add | Blend::Sub => true,
    }
}

/// One uniform's value for an item-space program: `components × count` numbers, flattened
/// (matrices column-major). Booleans are `Int` 0/1.
#[derive(Clone, PartialEq, Debug)]
pub enum UniformValue {
    Float(Vec<f32>),
    Int(Vec<i32>),
}

#[derive(Clone, PartialEq, Debug)]
pub struct Uniform {
    pub name: Box<str>,
    pub value: UniformValue,
}

/// A `sampler2D` uniform of an item-space program: which list texture it samples, how.
#[derive(Clone, PartialEq, Eq, Debug)]
pub struct SamplerUniform {
    pub name: Box<str>,
    /// Texture id ([`WHITE_TEXTURE`] for the white texel).
    pub texture: u32,
    /// [`Sampler`] bits.
    pub sampler: u32,
}

/// What a draw with `program != BUILTIN_PROGRAM` draws with: an item-space program (Godot's
/// custom `canvas_item` shader) and its values (Godot's `ShaderMaterial` parameters and instance
/// parameters). The executor's fragment stage computes Godot's `canvas.glsl` order around the
/// program's function:
///
/// ```text
/// COLOR = vertex colour × item modulate × texel   (all straight)
/// program(COLOR, UV)                              (the program may overwrite COLOR)
/// COLOR *= post_modulate                          (Godot's canvas modulate; white when unshaded)
/// ```
///
/// then premultiplies for every blend but [`Blend::PremulAlpha`], as the builtin program does. An
/// item drawn with a binding therefore carries the modulate WITHOUT the canvas modulate in its
/// [`Item`] row.
#[derive(Clone, PartialEq, Debug, Default)]
pub struct Binding {
    /// The executor's program id (registered with the executor beside the list, like a texture);
    /// 0 marks an unused slot.
    pub program: u32,
    /// Optional independently registered lit variant of `program`, zero when absent. The
    /// caller requests compilation, observes its id in the executor's program poll, and
    /// redraws the affected items when it settles. Until ready, use `program`.
    pub lit_program: u32,
    /// Straight RGBA multiplied in after the unlit program. The lit variant uses its
    /// item row's canvas tint instead.
    pub post_modulate: [f32; 4],
    /// Every uniform the program declares (an executor leaves an omitted one as GL last had it).
    pub uniforms: Vec<Uniform>,
    pub samplers: Vec<SamplerUniform>,
}

/// A point light, already expressed in the render target's coordinate system.
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct PointLight {
    /// Texture id. Replacing pixels under this id changes every record that names it;
    /// producers must redraw all items that include any such record. For a surface alias,
    /// rendering, resizing, freeing or reassigning its source surface also requires redrawing
    /// those items, even if the light record is unchanged. A surface samples itself as transparent.
    pub texture: u32,
    /// Affine transform from target position to normalized light texture UV, in Godot
    /// Transform2D column order. Includes the light's texture scale, offset and rotation.
    pub texture_matrix: [f32; 6],
    /// Light origin in target pixels and height scaled into target pixels.
    pub position: [f32; 3],
    /// Straight light colour. Godot multiplies its alpha by `energy` for LIGHT_ENERGY;
    /// LIGHT_COLOR's alpha is the sampled light texel's alpha.
    pub color: [f32; 4],
    pub energy: f32,
    pub blend: LightBlend,
}

/// PointLight2D blend modes, applied in the item's light-list order.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
#[repr(u32)]
pub enum LightBlend {
    #[default]
    Add = 0,
    Sub = 1,
    Mix = 2,
}

/// Per-item lighting state. `Item` keeps its ordinary unlit values for fallback and
/// dump compatibility. Every draw of a lit item supplies its own normal-map rectangle
/// orientation through `DrawLighting`.
#[derive(Clone, Debug, PartialEq)]
pub struct ItemLighting {
    /// Ascending indices into `DrawList::lights`, at most 15. Empty means unlit.
    pub lights: Vec<u32>,
    /// Composed item (and self) modulate before canvas tint, even for builtin draws.
    pub modulate: [f32; 4],
    /// Canvas tint, applied only to the unlit contribution.
    pub canvas_tint: [f32; 4],
    /// Item and canvas linear Transform2D columns, in that order. The item transform
    /// is before the canvas transform (including the command transform where applicable);
    /// the canvas transform maps canvas coordinates to target coordinates. The executor
    /// normalizes each column of each transform separately for NORMAL.
    pub item_transform: [f32; 4],
    pub canvas_transform: [f32; 4],
}

impl Default for ItemLighting {
    fn default() -> Self {
        Self {
            lights: Vec::new(),
            modulate: [1.0; 4],
            canvas_tint: [1.0; 4],
            item_transform: [1.0, 0.0, 0.0, 1.0],
            canvas_transform: [1.0, 0.0, 0.0, 1.0],
        }
    }
}

/// Per-draw canvas texture facts for a lit draw. They are draw state, so adjacent draws
/// with equal facts and sampler may merge even when their items have different light lists.
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct DrawLighting {
    /// Normal and specular texture ids, zero for the absent map.
    pub normal_map: u32,
    pub specular_map: u32,
    /// Original canvas texture specular colour and shininess (white with shininess 1 for
    /// an ordinary texture). The executor checks the original alpha against 0.999 and
    /// truncates the four components to 8 bits for the shader's SPECULAR_SHININESS.
    pub specular_shininess: [f32; 4],
    /// Sign of the source rectangle's width and height; [1, 1] for meshes.
    pub normal_sign: [f32; 2],
    /// Transpose of the source rectangle; false for meshes.
    pub transpose: bool,
}

impl Default for DrawLighting {
    fn default() -> Self {
        Self {
            normal_map: 0,
            specular_map: 0,
            specular_shininess: [1.0; 4],
            normal_sign: [1.0; 2],
            transpose: false,
        }
    }
}

/// Texel bytes shared with their producer, never copied into the list. A producer that
/// keeps a texture's pixels anyway (a receiver's payload store) queues them by reference: the list
/// holds one more count on the same allocation until the executor consumed it, so a frame that
/// uploads every texture at once (a viewer's first frame of a large scene) costs no second copy of
/// the whole texture set. `Arc<Vec<u8>>`, not `Arc<[u8]>`: wrapping a decoded `Vec` moves it
/// (`Arc<[u8]>::from` would copy it once more).
pub type SharedBytes = std::sync::Arc<Vec<u8>>;

/// The integer factor a `width`x`height` texture upload is reduced by to fit a context whose
/// `MAX_TEXTURE_SIZE` is `max_side` (1 when it fits): the side over the limit divided by it,
/// rounded up. A GLES3-class phone has 4096 where a desktop has 16384, and a host can send a wider
/// image, which the context would refuse. An executor reduces such an image with a box filter over
/// `k`x`k` blocks ([`downscaled_size`]); draws sample with normalized coordinates, so a reduced
/// texture draws the same image at a lower resolution. A `max_side` of 0 (a lost context, or a
/// caller that does not know) reduces nothing.
pub fn downscale_factor(width: u32, height: u32, max_side: u32) -> u32 {
    let side = width.max(height);
    if max_side == 0 || side <= max_side {
        1
    } else {
        side.div_ceil(max_side)
    }
}

/// The size of a `width`x`height` image reduced by `k` (each side rounded up, so no texel is lost:
/// reduced texel `x` holds source texels `k x` to `min(k x + k, width) - 1`).
pub fn downscaled_size(width: u32, height: u32, k: u32) -> (u32, u32) {
    (width.div_ceil(k), height.div_ceil(k))
}

mod downscale;
pub use downscale::{downscale_rgba8, mip_rgba8};

/// Reduce an RGBA16F image by keeping the first texel of each block, bit for bit.
pub fn downscale_texels_nearest(
    src: &[u8],
    width: u32,
    height: u32,
    k: u32,
    texel: usize,
) -> Vec<u8> {
    let (w, k) = (width as usize, k as usize);
    let (dw, dh) = downscaled_size(width, height, k as u32);
    let (dw, dh) = (dw as usize, dh as usize);
    let mut out = Vec::with_capacity(dw * dh * texel);
    for dy in 0..dh {
        for dx in 0..dw {
            let at = ((dy * k) * w + dx * k) * texel;
            out.extend_from_slice(&src[at..at + texel]);
        }
    }
    out
}

/// Where a [`TextureOp`]'s bytes are ([`DrawList::texture_data`]).
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum TextureBytes {
    /// `DrawList::texture_bytes[offset..offset + len]`: copied into the list's byte arena.
    Arena { offset: u32 },
    /// The whole of `DrawList::texture_shared[index]` (its length is the op's length exactly).
    Shared { index: u32 },
}

/// A texture operation to run before the frame's draws, in order.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum TextureOp {
    /// (Re)define texture `id` as `width × height` straight RGBA8, from `4·width·height` bytes at
    /// `bytes`.
    Upload {
        id: u32,
        width: u32,
        height: u32,
        bytes: TextureBytes,
    },
    Free {
        id: u32,
    },
    /// Change the logical size a custom shader reads, without uploading new pixels.
    Size {
        id: u32,
        width: u32,
        height: u32,
    },
    /// (Re)define texture `id` as `width × height` block-compressed texels of `format`, level 0
    /// only, from `len` bytes at `bytes` (`len` is the format's level-0 size,
    /// [`CompressedFormat::level_bytes`]). The executor uploads it only where the context
    /// exposes the format; texture-delivery `block` variants (render-stream/9) are its only source.
    UploadCompressed {
        id: u32,
        width: u32,
        height: u32,
        format: CompressedFormat,
        bytes: TextureBytes,
        len: u32,
    },
    /// (Re)define texture `id` as `width × height` RGBA half floats (`RGBA16F`, each channel an
    /// IEEE-754 binary16, little-endian), from `8·width·height` bytes at `bytes`. Godot's GLES3
    /// driver keeps a half-float image (`RH` to `RGBAH`) as `R16F` to `RGBA16F`
    /// (`texture_storage.cpp` `_get_gl_image_and_format`), so a shader reads its channels at half
    /// precision, which straight RGBA8 cannot carry. The texture is then sampled exactly as
    /// an RGBA8 one (level 0, the draw's own sampler; `RGBA16F` filters in WebGL 2 and GL ES 3).
    UploadHalf {
        id: u32,
        width: u32,
        height: u32,
        bytes: TextureBytes,
    },
    /// Define the levels below level 0 of texture `id`, whose level 0 is `width × height` texels
    /// of `format` and was uploaded by an earlier operation. `len` bytes at `bytes` hold level 1
    /// first and tightly packed ([`LevelFormat::lower_count`] levels); the chain ends at the last
    /// one. Any operation that redefines or frees `id` drops them.
    UploadLevels {
        id: u32,
        width: u32,
        height: u32,
        format: LevelFormat,
        bytes: TextureBytes,
        len: u32,
    },
    /// (Re)define texture `id` as an alias of surface `surface`'s colour texture (the list whose
    /// [`Target::surface`] is `surface`), resolved at every bind: a resized or re-rendered
    /// surface needs no new operation, and a surface that has no contents (never rendered,
    /// refused, freed, or the target being drawn itself) samples as [`TRANSPARENT_TEXTURE`].
    /// Texels are the surface's raw premultiplied render-target values, sampled with no
    /// conversion (Godot samples a render target as it holds it). A [`TextureOp::Free`] of `id`
    /// drops the alias.
    Surface { id: u32, surface: u32 },
}

impl TextureOp {
    /// The texture id the operation defines or frees.
    pub fn id(&self) -> u32 {
        match *self {
            TextureOp::Upload { id, .. }
            | TextureOp::UploadHalf { id, .. }
            | TextureOp::UploadCompressed { id, .. }
            | TextureOp::UploadLevels { id, .. }
            | TextureOp::Free { id }
            | TextureOp::Size { id, .. }
            | TextureOp::Surface { id, .. } => id,
        }
    }

    /// The byte length an upload reads at its `bytes` (None for a metadata operation or free).
    pub fn byte_len(&self) -> Option<(TextureBytes, usize)> {
        match *self {
            TextureOp::Upload {
                width,
                height,
                bytes,
                ..
            } => Some((bytes, 4 * width as usize * height as usize)),
            TextureOp::UploadHalf {
                width,
                height,
                bytes,
                ..
            } => Some((bytes, 8 * width as usize * height as usize)),
            TextureOp::UploadCompressed { bytes, len, .. }
            | TextureOp::UploadLevels { bytes, len, .. } => Some((bytes, len as usize)),
            TextureOp::Free { .. } | TextureOp::Surface { .. } | TextureOp::Size { .. } => None,
        }
    }
}

/// A block-compressed texture format, named for Godot's `Image.Format` it carries (the GL internal
/// format Godot's GLES3 driver picks for it, `texture_storage.cpp` `_get_gl_image_and_format`).
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum CompressedFormat {
    /// BC1 with alpha (`COMPRESSED_RGBA_S3TC_DXT1_EXT`).
    Dxt1,
    /// BC2 (`COMPRESSED_RGBA_S3TC_DXT3_EXT`).
    Dxt3,
    /// BC3 (`COMPRESSED_RGBA_S3TC_DXT5_EXT`).
    Dxt5,
    /// BC4 (`COMPRESSED_RED_RGTC1_EXT`).
    RgtcR,
    /// BC5 (`COMPRESSED_RED_GREEN_RGTC2_EXT`).
    RgtcRg,
    /// BC7 (`COMPRESSED_RGBA_BPTC_UNORM_EXT`).
    BptcRgba,
    /// ETC1 and ETC2 RGB (`COMPRESSED_RGB8_ETC2`: an ETC1 block is a valid ETC2 block).
    Etc2Rgb8,
    /// ETC2 RGB with punch-through alpha (`COMPRESSED_RGB8_PUNCHTHROUGH_ALPHA1_ETC2`).
    Etc2Rgb8A1,
    /// ETC2 RGBA (`COMPRESSED_RGBA8_ETC2_EAC`).
    Etc2Rgba8,
    /// EAC R11 unsigned / signed (`COMPRESSED_R11_EAC`, `COMPRESSED_SIGNED_R11_EAC`).
    EacR11,
    EacR11Signed,
    /// EAC RG11 unsigned / signed (`COMPRESSED_RG11_EAC`, `COMPRESSED_SIGNED_RG11_EAC`).
    EacRg11,
    EacRg11Signed,
    /// ASTC LDR 4×4 and 8×8 (`COMPRESSED_RGBA_ASTC_4x4_KHR`, `_8x8_KHR`).
    Astc4x4,
    Astc8x8,
}

impl CompressedFormat {
    /// The format for a Godot `Image.Format` name, if this list carries it.
    pub fn from_godot(name: &str) -> Option<CompressedFormat> {
        Some(match name {
            "DXT1" => CompressedFormat::Dxt1,
            "DXT3" => CompressedFormat::Dxt3,
            "DXT5" => CompressedFormat::Dxt5,
            "RGTC_R" => CompressedFormat::RgtcR,
            "RGTC_RG" => CompressedFormat::RgtcRg,
            "BPTC_RGBA" => CompressedFormat::BptcRgba,
            "ETC" | "ETC2_RGB8" => CompressedFormat::Etc2Rgb8,
            "ETC2_RGB8A1" => CompressedFormat::Etc2Rgb8A1,
            "ETC2_RGBA8" => CompressedFormat::Etc2Rgba8,
            "ETC2_R11" => CompressedFormat::EacR11,
            "ETC2_R11S" => CompressedFormat::EacR11Signed,
            "ETC2_RG11" => CompressedFormat::EacRg11,
            "ETC2_RG11S" => CompressedFormat::EacRg11Signed,
            "ASTC_4x4" => CompressedFormat::Astc4x4,
            "ASTC_8x8" => CompressedFormat::Astc8x8,
            _ => return None,
        })
    }

    /// Bytes per block.
    pub fn block_bytes(self) -> u32 {
        match self {
            CompressedFormat::Dxt1
            | CompressedFormat::RgtcR
            | CompressedFormat::Etc2Rgb8
            | CompressedFormat::Etc2Rgb8A1
            | CompressedFormat::EacR11
            | CompressedFormat::EacR11Signed => 8,
            _ => 16,
        }
    }

    /// The block's edge in texels (8 for ASTC 8×8, else 4).
    pub fn block_edge(self) -> u32 {
        if self == CompressedFormat::Astc8x8 {
            8
        } else {
            4
        }
    }

    /// Level 0's size: whole blocks covering `width × height`.
    pub fn level_bytes(self, width: u32, height: u32) -> u64 {
        let e = self.block_edge();
        u64::from(width.div_ceil(e)) * u64::from(height.div_ceil(e)) * u64::from(self.block_bytes())
    }
}

/// The texel layout of a texture's mip levels, the same for level 0 and the levels below it
/// ([`TextureOp::UploadLevels`]).
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum LevelFormat {
    Rgba8,
    Rgba16f,
    Compressed(CompressedFormat),
}

impl LevelFormat {
    /// One `width × height` level's size.
    pub fn level_bytes(self, width: u32, height: u32) -> u64 {
        match self {
            LevelFormat::Rgba8 => 4 * u64::from(width) * u64::from(height),
            LevelFormat::Rgba16f => 8 * u64::from(width) * u64::from(height),
            LevelFormat::Compressed(format) => format.level_bytes(width, height),
        }
    }

    /// How many levels below level 0 of a `width × height` texture `len` bytes hold, level 1
    /// first and tightly packed. None unless they are at least one whole level and nothing else.
    pub fn lower_count(self, width: u32, height: u32, len: u64) -> Option<u32> {
        let mut at = 0;
        for (level, w, h) in lower_levels(width, height) {
            at += self.level_bytes(w, h);
            if at >= len {
                return (at == len).then_some(level);
            }
        }
        None
    }
}

/// The levels below level 0 of a `width × height` texture as `(level, width, height)`, each side
/// half the one above and never below 1, down to 1×1 (Godot's and GL's mip chain).
pub fn lower_levels(width: u32, height: u32) -> impl Iterator<Item = (u32, u32, u32)> {
    let mut at = (0u32, width, height);
    std::iter::from_fn(move || {
        let (level, w, h) = at;
        if w <= 1 && h <= 1 {
            return None;
        }
        at = (level + 1, (w / 2).max(1), (h / 2).max(1));
        Some(at)
    })
}

/// Half-open ranges of changed elements, coalesced on insert.
#[derive(Clone, PartialEq, Eq, Debug, Default)]
pub struct Ranges(Vec<(u32, u32)>);

impl Ranges {
    pub fn as_slice(&self) -> &[(u32, u32)] {
        &self.0
    }
    pub fn is_empty(&self) -> bool {
        self.0.is_empty()
    }
    pub fn clear(&mut self) {
        self.0.clear();
    }
    /// Adds `[start, end)`, merging with the last range when they touch or overlap. Callers that
    /// add out of order still get correct (if less coalesced) ranges.
    pub fn add(&mut self, start: u32, end: u32) {
        if start >= end {
            return;
        }
        if let Some(last) = self.0.last_mut() {
            if start <= last.1 && end >= last.0 {
                last.0 = last.0.min(start);
                last.1 = last.1.max(end);
                return;
            }
        }
        self.0.push((start, end));
    }
    /// Total elements covered (ranges may overlap when added out of order).
    pub fn total(&self) -> u64 {
        self.0.iter().map(|(a, b)| u64::from(b - a)).sum()
    }
}

/// What changed since the executor last consumed the list.
#[derive(Clone, PartialEq, Eq, Debug, Default)]
pub struct Dirty {
    /// Everything: the executor re-uploads every array (first frame, a re-layout, a restored
    /// context).
    pub all: bool,
    pub items: Ranges,
    pub vertices: Ranges,
    pub indices: Ranges,
    /// The draw table changed (order, ranges or state).
    pub draws: bool,
    /// Changed [`DrawList::bindings`] slots (0-based slot indices).
    pub bindings: Ranges,
    /// Changed [`DrawList::instances`] elements.
    pub instances: Ranges,
    /// Changed point light records and per-item lighting rows, respectively.
    pub lights: Ranges,
    pub item_lighting: Ranges,
}

impl Dirty {
    pub fn clear(&mut self) {
        self.all = false;
        self.items.clear();
        self.vertices.clear();
        self.indices.clear();
        self.draws = false;
        self.bindings.clear();
        self.instances.clear();
        self.lights.clear();
        self.item_lighting.clear();
    }
    pub fn is_clean(&self) -> bool {
        !self.all
            && self.items.is_empty()
            && self.vertices.is_empty()
            && self.indices.is_empty()
            && !self.draws
            && self.bindings.is_empty()
            && self.instances.is_empty()
            && self.lights.is_empty()
            && self.item_lighting.is_empty()
    }
}

/// One frame's packed list. The producer owns it; an executor borrows it.
#[derive(Clone, Debug, Default)]
pub struct DrawList {
    pub target: Target,
    pub items: Vec<Item>,
    pub vertices: Vec<Vertex>,
    pub indices: Vec<u32>,
    pub draws: Vec<Draw>,
    /// Item-space program bindings; [`Draw::program`] `n > 0` is slot `n - 1`.
    pub bindings: Vec<Binding>,
    pub dirty: Dirty,
    pub texture_ops: Vec<TextureOp>,
    /// Logical texture dimensions for custom shaders, retained across `consumed`. Upload helpers
    /// default these to the source size, before an executor reduces the upload. A producer can
    /// replace them with Godot's size override without uploading pixels again. Ordered for
    /// deterministic draw-list debug digests. Not in PDL1/PDL2.
    pub texture_sizes: std::collections::BTreeMap<u32, [u32; 2]>,
    /// The textures whose lower levels are queued or on the GPU, with the bytes they take there.
    pub texture_levels: std::collections::BTreeMap<u32, u64>,
    /// The byte arena: uploads queued by copy ([`TextureBytes::Arena`]).
    pub texture_bytes: Vec<u8>,
    /// Uploads queued by reference ([`TextureBytes::Shared`]), released by [`Self::consumed`].
    pub texture_shared: Vec<SharedBytes>,
    /// The host's shader time for this frame, which item-space programs whose code reads
    /// `TIME` see (Godot's `RasterizerGLES3::time_total`, uploaded as a float: canvas.glsl's
    /// `time`). Zero when the producer has none.
    pub shader_time: f32,
    /// The back-buffer operations, in paint order (each `before` names a draw flagged
    /// [`DRAW_SCREEN_OPS`]). Part of the draw table: a producer rewrites them with the draws. Not
    /// in a `PDL1` dump.
    pub screen_ops: Vec<ScreenOp>,
    /// The instances [`DRAW_INSTANCED`] draws read (dirty ranges in [`Dirty::instances`]).
    /// Not in a `PDL1` dump.
    pub instances: Vec<Instance>,
    /// GPU-written ranges keyed by first instance. Their CPU bytes are unused.
    pub particle_ranges: std::collections::BTreeMap<u32, ParticleRange>,
    /// Each [`DRAW_INSTANCED`] draw's instance range, ascending by draw. Part of the draw
    /// table (a producer rewrites it with the draws). Not in a `PDL1` dump.
    pub instanced: Vec<InstancedDraw>,
    /// The depth tiles ([`DepthTile`]): target rectangles a later draw overwrites. With
    /// [`DrawList::depth_draws`] part of the draw table, and empty unless both are non-empty.
    /// Not in a `PDL1` dump.
    pub depth_tiles: Vec<DepthTile>,
    /// The draws an executor may depth-test against [`DrawList::depth_tiles`], ascending by
    /// draw ([`DepthDraw`]). Not in a `PDL1` dump.
    pub depth_draws: Vec<DepthDraw>,
    /// Dead back-buffer cells per canvas group. Optional facts an executor may use or ignore:
    /// rejecting these fragments produces exactly the same target pixels. Not in a PDL1 dump.
    pub group_cells: Vec<GroupCells>,
    /// Point light records. Their order defines the indices in `ItemLighting::lights`.
    /// Changes are marked in `Dirty::lights`. Lighting tables are absent from PDL1/PDL2.
    pub lights: Vec<PointLight>,
    /// Empty, or one row per item. Changes are marked in `Dirty::item_lighting`.
    pub item_lighting: Vec<ItemLighting>,
    /// Empty, or one optional entry per draw. A lit draw names Some; the producer rewrites
    /// this with the draw table. Every item referenced by such a draw carries a nonempty
    /// light list. Unlit draws have None, even in a list containing other lit draws.
    pub draw_lighting: Vec<Option<DrawLighting>>,
    /// Caller-registered builtin lit program id (zero until requested). The caller polls
    /// its registration and redraws builtin lit draws when ready, just as for a binding.
    pub builtin_lit_program: u32,
    /// The separate builtin variant for draws with [`DRAW_LIGHT_ONLY`].
    pub builtin_light_only_program: u32,
}

/// Non-overlapping dead rectangles of one gated clip group, inside its copy/scissor region.
/// Only the back-buffer draws in `draws` may reject fragments there; the closing composite
/// and target draws must never test against these cells. The owner's composite samples zero
/// alpha there, or has no triangle there, and no later screen reader observes the leftovers.
/// An executor may ignore these facts and draw the full group without changing any pixel.
#[derive(Clone, PartialEq, Eq, Debug, Default)]
pub struct GroupCells {
    /// Half-open indices in DrawList::draws, including the pre-owner, excluding the composite.
    pub draws: std::ops::Range<usize>,
    /// [x, y, width, height] in target pixels, top-left origin, coalesced from 16-pixel cells.
    pub rects: Vec<[i32; 4]>,
}

/// A rectangle of target pixels whose every pixel is overwritten, before anything reads it, by a
/// draw of depth level `level` ([`DepthDraw`]): the tile pre-pass of the cover walk's tile half
/// (`cover::tiles`). Tiles of one list never overlap.
///
/// The contract an executor may use, or ignore (drawing every draw in full paints the same
/// pixels): at a pixel inside a tile of level `L`, a draw listed in [`DrawList::depth_draws`]
/// with a level below `L` changes nothing that is ever seen, so its fragments there may be
/// rejected. The canvas-items executor does it with a depth test: the tiles drawn first into a
/// cleared depth buffer at `L`, then each listed draw tested at its own level, before the list's
/// first back-buffer operation.
#[derive(Clone, Copy, PartialEq, Eq, Debug, Default)]
pub struct DepthTile {
    /// `[x, y, w, h]` in target pixels, top-left origin, inside the target.
    pub rect: [i32; 4],
    /// 1 ..= [`MAX_DEPTH_LEVEL`].
    pub level: u32,
}

/// A draw that may be depth-tested against [`DrawList::depth_tiles`] at depth level `level`:
/// the number of covers (tile owners) at or before it in paint order. Only draws before the
/// list's first [`DRAW_SCREEN_OPS`] and [`DRAW_TO_BACK_BUFFER`] draw are listed, of the builtin
/// program and neither MSDF nor a group draw.
#[derive(Clone, Copy, PartialEq, Eq, Debug, Default)]
pub struct DepthDraw {
    /// Index in [`DrawList::draws`].
    pub draw: u32,
    /// 0 ..= [`MAX_DEPTH_LEVEL`] (0: below every tile).
    pub level: u32,
}

/// The highest depth level a list uses: an executor maps level `L` to a depth value with room
/// for `2 · (MAX_DEPTH_LEVEL + 1)` distinct steps, well inside a 16-bit depth buffer.
pub const MAX_DEPTH_LEVEL: u32 = 1023;

/// Draw `d`'s depth level in `list` ([`DrawList::depth_draws`]), or None when it is not listed
/// (or the list has no tiles).
pub fn depth_level(list: &DrawList, d: u32) -> Option<u32> {
    if list.depth_tiles.is_empty() {
        return None;
    }
    list.depth_draws
        .binary_search_by_key(&d, |e| e.draw)
        .ok()
        .map(|i| list.depth_draws[i].level)
}

impl DrawList {
    /// Update logical dimensions and notify the executor only when they change.
    pub fn set_texture_size(&mut self, id: u32, width: u32, height: u32) {
        if self.texture_sizes.insert(id, [width, height]) != Some([width, height]) {
            self.texture_ops.push(TextureOp::Size { id, width, height });
        }
    }

    /// The logical texel size of a custom shader's bound texture (white is always 1×1).
    pub fn texture_pixel_size(&self, id: u32) -> [f32; 2] {
        let [w, h] = if id == WHITE_TEXTURE {
            [1, 1]
        } else {
            self.texture_sizes.get(&id).copied().unwrap_or([1, 1])
        };
        [1.0 / w.max(1) as f32, 1.0 / h.max(1) as f32]
    }

    pub fn new(target: Target) -> Self {
        DrawList {
            target,
            dirty: Dirty {
                all: true,
                ..Dirty::default()
            },
            ..DrawList::default()
        }
    }

    /// Queue an upload of straight RGBA8 pixels (copied once into the list's byte arena).
    pub fn upload_texture(&mut self, id: u32, width: u32, height: u32, rgba: &[u8]) {
        debug_assert_eq!(rgba.len(), 4 * width as usize * height as usize);
        let bytes = self.arena(rgba);
        self.define_level0(id, width, height);
        self.texture_ops.push(TextureOp::Upload {
            id,
            width,
            height,
            bytes,
        });
    }

    /// Queue an upload of straight RGBA8 pixels by reference (no copy; [`SharedBytes`]).
    pub fn upload_texture_shared(&mut self, id: u32, width: u32, height: u32, rgba: SharedBytes) {
        debug_assert_eq!(rgba.len(), 4 * width as usize * height as usize);
        let bytes = self.share(rgba);
        self.define_level0(id, width, height);
        self.texture_ops.push(TextureOp::Upload {
            id,
            width,
            height,
            bytes,
        });
    }

    /// Reserve room for an upload and return the bytes to fill (no intermediate copy).
    pub fn upload_texture_in_place(&mut self, id: u32, width: u32, height: u32) -> &mut [u8] {
        let offset = self.texture_bytes.len();
        let len = 4 * width as usize * height as usize;
        self.texture_bytes.resize(offset + len, 0);
        self.define_level0(id, width, height);
        self.texture_ops.push(TextureOp::Upload {
            id,
            width,
            height,
            bytes: TextureBytes::Arena {
                offset: offset as u32,
            },
        });
        &mut self.texture_bytes[offset..offset + len]
    }

    /// Queue an upload of RGBA half floats, 8 bytes a texel ([`TextureOp::UploadHalf`]; copied
    /// once into the byte arena).
    pub fn upload_half_texture(&mut self, id: u32, width: u32, height: u32, rgba16f: &[u8]) {
        debug_assert_eq!(rgba16f.len(), 8 * width as usize * height as usize);
        let bytes = self.arena(rgba16f);
        self.define_level0(id, width, height);
        self.texture_ops.push(TextureOp::UploadHalf {
            id,
            width,
            height,
            bytes,
        });
    }

    /// [`Self::upload_half_texture`] by reference (no copy).
    pub fn upload_half_texture_shared(
        &mut self,
        id: u32,
        width: u32,
        height: u32,
        rgba16f: SharedBytes,
    ) {
        debug_assert_eq!(rgba16f.len(), 8 * width as usize * height as usize);
        let bytes = self.share(rgba16f);
        self.define_level0(id, width, height);
        self.texture_ops.push(TextureOp::UploadHalf {
            id,
            width,
            height,
            bytes,
        });
    }

    /// Queue an upload of block-compressed level-0 bytes (copied once into the byte arena).
    pub fn upload_compressed_texture(
        &mut self,
        id: u32,
        width: u32,
        height: u32,
        format: CompressedFormat,
        level0: &[u8],
    ) {
        debug_assert_eq!(level0.len() as u64, format.level_bytes(width, height));
        let len = level0.len() as u32;
        let bytes = self.arena(level0);
        self.define_level0(id, width, height);
        self.texture_ops.push(TextureOp::UploadCompressed {
            id,
            width,
            height,
            format,
            bytes,
            len,
        });
    }

    /// [`Self::upload_compressed_texture`] by reference (no copy).
    pub fn upload_compressed_texture_shared(
        &mut self,
        id: u32,
        width: u32,
        height: u32,
        format: CompressedFormat,
        level0: SharedBytes,
    ) {
        debug_assert_eq!(level0.len() as u64, format.level_bytes(width, height));
        let len = level0.len() as u32;
        let bytes = self.share(level0);
        self.define_level0(id, width, height);
        self.texture_ops.push(TextureOp::UploadCompressed {
            id,
            width,
            height,
            format,
            bytes,
            len,
        });
    }

    fn arena(&mut self, data: &[u8]) -> TextureBytes {
        let offset = self.texture_bytes.len() as u32;
        self.texture_bytes.extend_from_slice(data);
        TextureBytes::Arena { offset }
    }

    fn share(&mut self, data: SharedBytes) -> TextureBytes {
        let index = self.texture_shared.len() as u32;
        self.texture_shared.push(data);
        TextureBytes::Shared { index }
    }

    /// The `len` bytes an upload reads at `bytes`, or None when they are not in the list (an
    /// arena range past its end, or a shared entry that is missing or not exactly `len` long).
    pub fn texture_data(&self, bytes: TextureBytes, len: usize) -> Option<&[u8]> {
        match bytes {
            TextureBytes::Arena { offset } => {
                let start = offset as usize;
                self.texture_bytes.get(start..start.checked_add(len)?)
            }
            TextureBytes::Shared { index } => self
                .texture_shared
                .get(index as usize)
                .filter(|b| b.len() == len)
                .map(|b| &b[..]),
        }
    }

    /// The queued uploads' bytes, `(copied into the arena, shared by reference)`.
    pub fn queued_texture_bytes(&self) -> (u64, u64) {
        (
            self.texture_bytes.len() as u64,
            self.texture_shared.iter().map(|b| b.len() as u64).sum(),
        )
    }

    fn define_level0(&mut self, id: u32, width: u32, height: u32) {
        self.texture_sizes.insert(id, [width, height]);
        self.texture_levels.remove(&id);
    }

    /// Queue the levels below level 0 of texture `id` ([`TextureOp::UploadLevels`]), copied into
    /// the byte arena when `arena`, else shared. False, with nothing queued, unless `levels` is at
    /// least one whole level of a `width × height` texture of `format` and nothing else.
    pub fn upload_levels(
        &mut self,
        id: u32,
        width: u32,
        height: u32,
        format: LevelFormat,
        levels: &SharedBytes,
        arena: bool,
    ) -> bool {
        let len = levels.len() as u64;
        if format.lower_count(width, height, len).is_none() {
            return false;
        }
        let bytes = if arena {
            self.arena(levels)
        } else {
            self.share(levels.clone())
        };
        self.texture_levels.insert(id, len);
        self.texture_ops.push(TextureOp::UploadLevels {
            id,
            width,
            height,
            format,
            bytes,
            len: len as u32,
        });
        true
    }

    pub fn free_texture(&mut self, id: u32) {
        self.texture_sizes.remove(&id);
        self.texture_levels.remove(&id);
        self.texture_ops.push(TextureOp::Free { id });
    }

    /// Queue an alias of texture `id` to surface `surface` ([`TextureOp::Surface`]).
    pub fn alias_surface(&mut self, id: u32, surface: u32) {
        self.texture_levels.remove(&id);
        self.texture_ops.push(TextureOp::Surface { id, surface });
    }

    /// Set binding slot `slot` (0-based; draws name it as `slot + 1`), growing the table, and mark
    /// it dirty only when it changed. Returns whether it changed.
    pub fn set_binding(&mut self, slot: u32, binding: Binding) -> bool {
        let i = slot as usize;
        if self.bindings.len() <= i {
            self.bindings.resize_with(i + 1, Binding::default);
        }
        if self.bindings[i] == binding {
            return false;
        }
        self.bindings[i] = binding;
        self.dirty.bindings.add(slot, slot + 1);
        true
    }

    /// After an executor consumed the list: forget the dirty ranges and the texture operations.
    pub fn consumed(&mut self) {
        self.dirty.clear();
        self.texture_ops.clear();
        self.texture_bytes.clear();
        self.texture_shared.clear();
    }

    /// Draw calls an executor issues for this list once it merges runs of adjacent draws
    /// ([`mergeable`] against the run's state, [`merged`]) of one depth level ([`depth_level`]).
    pub fn merged_draw_count(&self) -> usize {
        let mut count = 0;
        let mut run: Option<(Draw, Option<u32>, Option<DrawLighting>)> = None;
        for (i, d) in self.draws.iter().enumerate() {
            if d.index_count == 0 {
                continue;
            }
            let depth = depth_level(self, i as u32);
            let lighting = self.draw_lighting.get(i).copied().flatten();
            run = Some(match run {
                Some((r, rd, rl)) if rd == depth && rl == lighting
                    && (lighting.is_none() || r.sampler == d.sampler) && mergeable(&r, d) => (merged(&r, d), rd, rl),
                _ => {
                    count += 1;
                    (*d, depth, lighting)
                }
            });
        }
        count
    }
}

/// Whether `next` can extend the run `prev` (one draw, or a run's state from [`merged`]) into one
/// draw call: touching index ranges and equal state, where a [`DRAW_UNTEXTURED`] side's texture and
/// sampler match anything, and a [`DRAW_SCREEN_OPS`] `next` never joins (its operations run before
/// it), nor does a [`DRAW_INSTANCED`] draw on either side. Without untextured, instanced draws
/// or screen operations this is plain equality of adjacent draws.
pub fn mergeable(prev: &Draw, next: &Draw) -> bool {
    let untextured = (prev.flags | next.flags) & DRAW_UNTEXTURED != 0;
    prev.first_index + prev.index_count == next.first_index
        && (untextured || (prev.texture == next.texture && prev.sampler == next.sampler))
        && prev.blend == next.blend
        && prev.program == next.program
        && (prev.flags & !(DRAW_UNTEXTURED | DRAW_SCREEN_OPS))
            == (next.flags & !(DRAW_UNTEXTURED | DRAW_SCREEN_OPS))
        && next.flags & DRAW_SCREEN_OPS == 0
        && (prev.flags | next.flags) & DRAW_INSTANCED == 0
        && (prev.flags & DRAW_SCISSOR == 0 || prev.scissor == next.scissor)
        && (prev.flags & DRAW_MSDF == 0 || prev.msdf == next.msdf)
}

/// The state of run `run` extended by `next` (which [`mergeable`] admitted): the index range
/// grows, and a run that was untextured so far takes a textured `next`'s texture and sampler (and
/// stops being untextured), which is what the merged call binds.
pub fn merged(run: &Draw, next: &Draw) -> Draw {
    let mut out = *run;
    out.index_count += next.index_count;
    if run.flags & DRAW_UNTEXTURED != 0 && next.flags & DRAW_UNTEXTURED == 0 {
        out.texture = next.texture;
        out.sampler = next.sampler;
        out.flags &= !DRAW_UNTEXTURED;
    }
    out
}

pub mod alpha;
pub mod cover;
pub mod damage;
pub mod opacity;
pub mod plan;

/// `PDL1`: a byte dump of one frame's list for tests and evidence. Never on the frame path. It
/// holds the POD arrays only: [`DrawList::bindings`] are not in it.
///
/// ```text
/// "PDL1" u32 version u32 width u32 height u32 format f32×4 clear
/// u32 items u32 vertices u32 indices u32 draws
/// Item×items Vertex×vertices u32×indices Draw×draws      (all little-endian, packed)
/// ```
///
/// Version 1 draws are 44 bytes ([`Draw`] without [`Draw::msdf`]); version 2 draws are the whole
/// 52-byte [`Draw`]. [`encode`] writes version 1 unless a draw has [`DRAW_MSDF`], so a list with no
/// MSDF draw dumps exactly as before; [`decode`] reads both.
///
/// `PDL2` (render-stream/16 viewport surfaces) is `PDL1` plus the list's surface facts: the
/// header's counts are preceded by `u32 surface` ([`Target::surface`]) and followed by
/// `u32 aliases`, and the arrays by `(u32 id, u32 surface)×aliases`, the list's
/// [`TextureOp::Surface`] operations in order. [`pdl1::encode`] writes `PDL1` for a root list
/// without aliases (every list before /16), `PDL2` otherwise; [`pdl1::decode`] reads both.
pub mod fill;
pub mod lift;

pub mod pdl1 {
    use super::*;

    pub const MAGIC: &[u8; 4] = b"PDL1";
    /// The `PDL2` dump's magic (a surface list, or one with [`TextureOp::Surface`] aliases).
    pub const MAGIC2: &[u8; 4] = b"PDL2";
    /// The header's format word carries [`Target::opaque`] in this bit.
    pub const OPAQUE_BIT: u32 = 1 << 8;

    /// Bytes of one version-1 draw: [`Draw`] up to [`Draw::msdf`].
    pub const DRAW_V1_BYTES: usize = 44;
    pub const DRAW_V2_BYTES: usize = std::mem::size_of::<Draw>();

    pub fn encode(list: &DrawList) -> Vec<u8> {
        let version = if list.draws.iter().any(|d| d.flags & DRAW_MSDF != 0) {
            2u32
        } else {
            1
        };
        let draw_bytes = if version == 1 {
            DRAW_V1_BYTES
        } else {
            DRAW_V2_BYTES
        };
        let mut out = Vec::with_capacity(
            48 + list.items.len() * 48
                + list.vertices.len() * 36
                + list.indices.len() * 4
                + list.draws.len() * draw_bytes,
        );
        let aliases: Vec<(u32, u32)> = list
            .texture_ops
            .iter()
            .filter_map(|op| match *op {
                TextureOp::Surface { id, surface } => Some((id, surface)),
                _ => None,
            })
            .collect();
        let v2 = list.target.surface != ROOT_SURFACE || !aliases.is_empty();
        out.extend_from_slice(if v2 { MAGIC2 } else { MAGIC });
        // The format word's bit 8 is `Target::opaque` (the earliest dumps never set it).
        for v in [
            version,
            list.target.width,
            list.target.height,
            list.target.format as u32 | if list.target.opaque { OPAQUE_BIT } else { 0 },
        ] {
            out.extend_from_slice(&v.to_le_bytes());
        }
        for c in list.target.clear {
            out.extend_from_slice(&c.to_le_bytes());
        }
        if v2 {
            out.extend_from_slice(&list.target.surface.to_le_bytes());
        }
        for n in [
            list.items.len(),
            list.vertices.len(),
            list.indices.len(),
            list.draws.len(),
        ] {
            out.extend_from_slice(&(n as u32).to_le_bytes());
        }
        if v2 {
            out.extend_from_slice(&(aliases.len() as u32).to_le_bytes());
        }
        out.extend_from_slice(bytemuck::cast_slice(&list.items));
        out.extend_from_slice(bytemuck::cast_slice(&list.vertices));
        out.extend_from_slice(bytemuck::cast_slice(&list.indices));
        for d in &list.draws {
            out.extend_from_slice(&bytemuck::bytes_of(d)[..draw_bytes]);
        }
        for (id, surface) in aliases {
            out.extend_from_slice(&id.to_le_bytes());
            out.extend_from_slice(&surface.to_le_bytes());
        }
        out
    }

    pub fn decode(bytes: &[u8]) -> Result<DrawList, String> {
        let u32_at = |o: usize| -> Result<u32, String> {
            bytes
                .get(o..o + 4)
                .map(|b| u32::from_le_bytes([b[0], b[1], b[2], b[3]]))
                .ok_or_else(|| "PDL1: truncated header".to_string())
        };
        let v2 = match bytes.get(0..4) {
            Some(m) if m == MAGIC.as_slice() => false,
            Some(m) if m == MAGIC2.as_slice() => true,
            _ => return Err("PDL1: bad magic".into()),
        };
        // PDL2 moves the counts back by its `surface` word.
        let shift = if v2 { 4 } else { 0 };
        let draw_bytes = match u32_at(4)? {
            1 => DRAW_V1_BYTES,
            2 => DRAW_V2_BYTES,
            _ => return Err("PDL1: unknown version".into()),
        };
        let word = u32_at(16)?;
        let format = match word & !OPAQUE_BIT {
            0 => Format::Rgb10A2,
            1 => Format::Rgba8,
            f => return Err(format!("PDL1: unknown format {f}")),
        };
        let mut clear = [0f32; 4];
        for (i, c) in clear.iter_mut().enumerate() {
            *c = f32::from_bits(u32_at(20 + 4 * i)?);
        }
        let surface = if v2 { u32_at(36)? } else { ROOT_SURFACE };
        let counts = [
            u32_at(36 + shift)? as usize,
            u32_at(40 + shift)? as usize,
            u32_at(44 + shift)? as usize,
            u32_at(48 + shift)? as usize,
        ];
        let alias_count = if v2 { u32_at(52 + shift)? as usize } else { 0 };
        let mut o = 52 + if v2 { 2 * shift } else { 0 };
        let mut take = |n: usize| -> Result<&[u8], String> {
            let s = bytes
                .get(o..o + n)
                .ok_or_else(|| "PDL1: truncated arrays".to_string())?;
            o += n;
            Ok(s)
        };
        let items: Vec<Item> = bytemuck::pod_collect_to_vec(take(counts[0] * 48)?);
        let vertices: Vec<Vertex> = bytemuck::pod_collect_to_vec(take(counts[1] * 36)?);
        let indices: Vec<u32> = bytemuck::pod_collect_to_vec(take(counts[2] * 4)?);
        let draws: Vec<Draw> = take(counts[3] * draw_bytes)?
            .chunks_exact(draw_bytes)
            .map(|b| {
                let mut d = Draw::default();
                bytemuck::bytes_of_mut(&mut d)[..draw_bytes].copy_from_slice(b);
                d
            })
            .collect();
        let texture_ops: Vec<TextureOp> = take(alias_count * 8)?
            .chunks_exact(8)
            .map(|b| TextureOp::Surface {
                id: u32::from_le_bytes([b[0], b[1], b[2], b[3]]),
                surface: u32::from_le_bytes([b[4], b[5], b[6], b[7]]),
            })
            .collect();
        if o != bytes.len() {
            return Err("PDL1: trailing bytes".into());
        }
        Ok(DrawList {
            target: Target {
                width: u32_at(8)?,
                height: u32_at(12)?,
                format,
                clear,
                opaque: word & OPAQUE_BIT != 0,
                surface,
            },
            items,
            vertices,
            indices,
            draws,
            bindings: Vec::new(),
            dirty: Dirty {
                all: true,
                ..Dirty::default()
            },
            texture_ops,
            texture_bytes: Vec::new(),
            texture_shared: Vec::new(),
            texture_sizes: Default::default(),
            texture_levels: Default::default(),
            shader_time: 0.0,
            screen_ops: Vec::new(),
            instances: Vec::new(),
            instanced: Vec::new(),
            particle_ranges: Default::default(),
            depth_tiles: Vec::new(),
            depth_draws: Vec::new(),
            group_cells: Vec::new(),
            lights: Vec::new(),
            item_lighting: Vec::new(),
            draw_lighting: Vec::new(),
            builtin_lit_program: 0,
            builtin_light_only_program: 0,
        })
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn custom_shader_texel_size_tracks_logical_size_and_white() {
        let mut list = DrawList::default();
        list.upload_texture(7, 4, 2, &[255; 32]);
        assert_eq!(list.texture_pixel_size(7), [0.25, 0.5]);
        list.set_texture_size(7, 16, 8);
        assert_eq!(list.texture_pixel_size(7), [0.0625, 0.125]);
        list.consumed();
        assert_eq!(list.texture_pixel_size(7), [0.0625, 0.125]);
        list.texture_sizes.insert(WHITE_TEXTURE, [16, 8]);
        assert_eq!(list.texture_pixel_size(WHITE_TEXTURE), [1.0, 1.0]);
        list.free_texture(7);
        assert!(!list.texture_sizes.contains_key(&7));
    }

    #[test]
    fn instanced_draws_never_merge() {
        let a = Draw {
            index_count: 6,
            ..Draw::default()
        };
        let b = Draw {
            first_index: 6,
            index_count: 6,
            ..Draw::default()
        };
        assert!(mergeable(&a, &b));
        for (p, n) in [
            (DRAW_INSTANCED, 0),
            (0, DRAW_INSTANCED),
            (DRAW_INSTANCED, DRAW_INSTANCED),
        ] {
            let (mut a, mut b) = (a, b);
            a.flags |= p;
            b.flags |= n;
            assert!(!mergeable(&a, &b));
        }
        assert_eq!(std::mem::size_of::<Instance>(), 64);
    }

    #[test]
    fn sizes_are_the_contract() {
        assert_eq!(std::mem::size_of::<Item>(), 48);
        assert_eq!(std::mem::size_of::<Vertex>(), 36);
        assert_eq!(std::mem::size_of::<Draw>(), 52);
        assert_eq!(std::mem::offset_of!(Draw, msdf), pdl1::DRAW_V1_BYTES);
    }

    #[test]
    fn ranges_coalesce_touching_and_overlapping() {
        let mut r = Ranges::default();
        r.add(0, 3);
        r.add(3, 5);
        r.add(4, 9);
        r.add(12, 13);
        r.add(5, 5);
        assert_eq!(r.as_slice(), &[(0, 9), (12, 13)]);
        assert_eq!(r.total(), 10);
    }

    #[test]
    fn merge_only_adjacent_equal_state() {
        let a = Draw {
            first_index: 0,
            index_count: 6,
            ..Draw::default()
        };
        let b = Draw {
            first_index: 6,
            index_count: 6,
            ..Draw::default()
        };
        let c = Draw {
            first_index: 12,
            index_count: 3,
            texture: 2,
            ..Draw::default()
        };
        let d = Draw {
            first_index: 15,
            index_count: 3,
            texture: 2,
            ..Draw::default()
        };
        let list = DrawList {
            draws: vec![a, b, c, d],
            ..DrawList::default()
        };
        assert_eq!(list.merged_draw_count(), 2);
        let scissored = Draw {
            flags: DRAW_SCISSOR,
            scissor: [0, 0, 4, 4],
            ..b
        };
        let list = DrawList {
            draws: vec![a, scissored],
            ..DrawList::default()
        };
        assert_eq!(list.merged_draw_count(), 2);
    }

    #[test]
    fn light_lists_are_per_item_and_do_not_split_equal_draw_state() {
        let a = Draw { index_count: 6, ..Draw::default() };
        let b = Draw { first_index: 6, index_count: 6, ..Draw::default() };
        let facts = DrawLighting::default();
        let mut list = DrawList {
            draws: vec![a, b],
            indices: vec![0; 12],
            item_lighting: vec![ItemLighting { lights: vec![0], ..Default::default() }, ItemLighting { lights: vec![1, 2], ..Default::default() }],
            draw_lighting: vec![Some(facts), Some(facts)],
            ..DrawList::default()
        };
        let mut calls = Vec::new();
        plan::plan_calls(&list, |_| true, |_| true, &mut calls);
        assert_eq!(calls.len(), 1);
        assert_eq!(list.merged_draw_count(), 1);
        list.draw_lighting[1] = Some(DrawLighting { normal_map: 5, ..facts });
        plan::plan_calls(&list, |_| true, |_| true, &mut calls);
        assert_eq!(calls.len(), 2);
        assert_eq!(list.merged_draw_count(), 2);
    }

    #[test]
    fn lit_untextured_draws_require_equal_samplers() {
        let a = Draw {
            index_count: 6,
            flags: DRAW_UNTEXTURED,
            ..Draw::default()
        };
        for flags in [0, DRAW_UNTEXTURED] {
            let b = Draw {
                first_index: 6, index_count: 6, flags, sampler: Sampler::LINEAR,
                ..Draw::default()
            };
            let mut list = DrawList {
                draws: vec![a, b],
                indices: vec![0; 12],
                draw_lighting: vec![Some(DrawLighting::default()); 2],
                ..DrawList::default()
            };
            let mut calls = Vec::new();
            for slots in [1, 4] {
                plan::plan_calls_with_options(
                    &list, plan::PlanOptions { texture_slots: slots }, |_| true, |_| true, &mut calls,
                );
                assert_eq!(calls.len(), 2, "lit draws with different samplers, slots={slots}");
            }
            assert_eq!(list.merged_draw_count(), 2);
            list.draws[1].sampler = a.sampler;
            plan::plan_calls(&list, |_| true, |_| true, &mut calls);
            assert_eq!(calls.len(), 1);
            assert_eq!(list.merged_draw_count(), 1);
        }
    }

    #[test]
    fn pdl2_round_trips_a_surface_list_and_its_aliases() {
        let mut list = DrawList::new(Target {
            width: 48,
            height: 24,
            format: Format::Rgba8,
            clear: [0.0; 4],
            opaque: false,
            surface: 7,
        });
        list.indices.extend_from_slice(&[0, 0, 0]);
        list.draws.push(Draw {
            index_count: 3,
            texture: 9,
            ..Draw::default()
        });
        list.alias_surface(9, 3);
        list.upload_texture(4, 1, 1, &[1, 2, 3, 4]);
        list.alias_surface(11, 7);
        let bytes = pdl1::encode(&list);
        assert_eq!(&bytes[0..4], pdl1::MAGIC2);
        let back = pdl1::decode(&bytes).unwrap();
        assert_eq!(back.target, list.target);
        assert_eq!(back.draws, list.draws);
        // Only the aliases are dumped (uploads never are).
        assert_eq!(
            back.texture_ops,
            vec![
                TextureOp::Surface { id: 9, surface: 3 },
                TextureOp::Surface { id: 11, surface: 7 }
            ]
        );
        // A root list without aliases still dumps as PDL1, byte for byte.
        list.target.surface = ROOT_SURFACE;
        list.texture_ops.retain(|op| !matches!(op, TextureOp::Surface { .. }));
        let bytes = pdl1::encode(&list);
        assert_eq!(&bytes[0..4], pdl1::MAGIC);
        assert_eq!(pdl1::decode(&bytes).unwrap().target, list.target);
        assert!(pdl1::decode(&bytes[..bytes.len() - 1]).is_err());
    }

    #[test]
    fn pdl1_round_trips() {
        let mut list = DrawList::new(Target {
            width: 64,
            height: 32,
            format: Format::Rgb10A2,
            clear: [0.2, 0.2, 0.4, 1.0],
            opaque: true,
            surface: ROOT_SURFACE,
        });
        list.items.push(Item {
            xform: [1.0, 0.0, 0.0, 1.0, 3.0, 4.0],
            modulate: [1.0; 4],
            ..Item::default()
        });
        list.vertices.push(Vertex {
            pos: [1.0, 2.0],
            uv: [0.5, 0.5],
            color: [1.0; 4],
            item: 0,
        });
        list.indices.extend_from_slice(&[0, 0, 0]);
        list.draws.push(Draw {
            index_count: 3,
            ..Draw::default()
        });
        let bytes = pdl1::encode(&list);
        // No MSDF draw: version 1, 44-byte draws.
        assert_eq!(&bytes[4..8], &1u32.to_le_bytes());
        assert_eq!(bytes.len(), 52 + 48 + 36 + 12 + 44);
        let back = pdl1::decode(&bytes).unwrap();
        assert_eq!(back.target, list.target);
        assert_eq!(back.items, list.items);
        assert_eq!(back.vertices, list.vertices);
        assert_eq!(back.indices, list.indices);
        assert_eq!(back.draws, list.draws);

        list.draws.push(Draw {
            first_index: 0,
            index_count: 3,
            texture: 7,
            flags: DRAW_MSDF,
            msdf: [24.0, 0.375],
            ..Draw::default()
        });
        let bytes = pdl1::encode(&list);
        assert_eq!(&bytes[4..8], &2u32.to_le_bytes());
        assert_eq!(bytes.len(), 52 + 48 + 36 + 12 + 2 * 52);
        let back = pdl1::decode(&bytes).unwrap();
        assert_eq!(back.draws, list.draws);
    }

    #[test]
    fn msdf_draws_merge_only_with_equal_parameters() {
        let a = Draw {
            first_index: 0,
            index_count: 6,
            texture: 3,
            flags: DRAW_MSDF,
            msdf: [24.0, 0.0],
            ..Draw::default()
        };
        let same = Draw {
            first_index: 6,
            ..a
        };
        let outline = Draw {
            first_index: 12,
            msdf: [24.0, 1.0],
            ..a
        };
        let plain = Draw {
            first_index: 18,
            flags: 0,
            msdf: [0.0; 2],
            ..a
        };
        assert!(mergeable(&a, &same));
        assert!(!mergeable(&same, &outline));
        assert!(!mergeable(&outline, &plain));
        // Without the flag the parameters are ignored.
        let plain2 = Draw {
            first_index: 24,
            msdf: [9.0, 9.0],
            ..plain
        };
        assert!(mergeable(&plain, &plain2));
    }

    #[test]
    fn a_draw_after_screen_operations_starts_a_call_and_its_successors_join_it() {
        let a = Draw {
            first_index: 0,
            index_count: 6,
            ..Draw::default()
        };
        let ops = Draw {
            first_index: 6,
            flags: DRAW_SCREEN_OPS,
            ..a
        };
        let next = Draw {
            first_index: 12,
            ..a
        };
        assert!(!mergeable(&a, &ops));
        assert!(mergeable(&ops, &next));
        let bb = Draw {
            flags: DRAW_TO_BACK_BUFFER,
            ..next
        };
        assert!(
            !mergeable(&ops, &bb),
            "the target and the back buffer never share a call"
        );
    }

    #[test]
    fn the_four_slot_program_takes_only_plain_draws_of_level_0() {
        let plain = Draw {
            index_count: 6,
            ..Draw::default()
        };
        assert!(plan::slot_eligible(&plain));
        let with = |flags: u32| Draw { flags, ..plain };
        for flags in [
            DRAW_LOWER_LEVELS,
            DRAW_GROUP_CLIP,
            DRAW_GROUP_COMPOSITE,
            DRAW_INSTANCED,
        ] {
            assert!(!plan::slot_eligible(&with(flags)), "{flags}");
        }
        assert!(plan::slot_eligible(&with(DRAW_SCISSOR | DRAW_UNTEXTURED)));
        assert!(!plan::slot_eligible(&Draw {
            program: 1,
            ..plain
        }));
    }

    /// The cost of the mark: an untextured draw, which samples nothing, does not join a marked
    /// run, so alternating sprites and rectangles keep a call each.
    #[test]
    fn marked_sprites_and_untextured_rectangles_alternate_without_joining() {
        let calls = |mark: u32| {
            let draws: Vec<Draw> = (0..8)
                .map(|i| Draw {
                    first_index: 6 * i,
                    index_count: 6,
                    texture: if i % 2 == 0 { 3 } else { WHITE_TEXTURE },
                    sampler: if i % 2 == 0 && mark != 0 {
                        Sampler::LINEAR | Sampler::MIPMAP
                    } else {
                        Sampler::LINEAR
                    },
                    flags: if i % 2 == 0 { mark } else { DRAW_UNTEXTURED },
                    ..Draw::default()
                })
                .collect();
            let list = DrawList {
                indices: vec![0; 6 * draws.len()],
                draws,
                ..DrawList::default()
            };
            let planned = [1, 4].map(|texture_slots| {
                let mut out = Vec::new();
                let options = plan::PlanOptions { texture_slots };
                plan::plan_calls_with_options(&list, options, |_| true, |_| true, &mut out);
                out.len()
            });
            (planned, list.merged_draw_count())
        };
        assert_eq!(calls(0), ([1, 1], 1));
        assert_eq!(calls(DRAW_LOWER_LEVELS), ([8, 8], 8));
    }

    #[test]
    fn draws_that_sample_lower_levels_join_their_like_outside_the_four_slot_batcher() {
        let at = |first: u32, texture: u32, flags: u32| Draw {
            first_index: first,
            index_count: 6,
            texture,
            sampler: Sampler::LINEAR | Sampler::MIPMAP,
            flags,
            ..Draw::default()
        };
        let low = DRAW_LOWER_LEVELS;
        for slots in [1, 4] {
            let plan = |draws: Vec<Draw>| {
                let list = DrawList {
                    indices: vec![0; 6 * draws.len()],
                    draws,
                    ..DrawList::default()
                };
                let mut calls = Vec::new();
                let options = plan::PlanOptions {
                    texture_slots: slots,
                };
                let counts =
                    plan::plan_calls_with_options(&list, options, |_| true, |_| true, &mut calls);
                (calls.len(), list.merged_draw_count(), counts.breaks)
            };
            // Equal state, the mark included: one call, as for any other draws.
            let (calls, merged, breaks) = plan(vec![at(0, 3, low), at(6, 3, low), at(12, 3, low)]);
            assert_eq!((calls, merged), (1, 1), "{slots} slots");
            assert_eq!(breaks.other_flags, 0, "{slots} slots");
            // The mark is part of the state.
            for (a, b) in [(low, 0), (0, low)] {
                let (calls, merged, breaks) = plan(vec![at(0, 3, a), at(6, 3, b)]);
                assert_eq!((calls, merged), (2, 2), "{slots} slots, {a} {b}");
                assert_eq!(breaks.other_flags, 1, "{slots} slots, {a} {b}");
            }
            // Two textures stay two calls: four slots do not take a marked draw.
            let (calls, merged, breaks) = plan(vec![at(0, 3, low), at(6, 4, low)]);
            assert_eq!((calls, merged), (2, 2), "{slots} slots");
            assert_eq!(breaks.texture, 1, "{slots} slots");
        }
    }

    #[test]
    fn untextured_draws_join_a_textured_run_without_bridging_two_textures() {
        let at = |first: u32, texture: u32, sampler: u32, flags: u32| Draw {
            first_index: first,
            index_count: 6,
            texture,
            sampler,
            flags,
            ..Draw::default()
        };
        let w = |first| at(first, WHITE_TEXTURE, 0, DRAW_UNTEXTURED);
        // W A W A W: one call bound to texture 3 (sampler 1).
        let list = DrawList {
            draws: vec![w(0), at(6, 3, 1, 0), w(12), at(18, 3, 1, 0), w(24)],
            ..DrawList::default()
        };
        assert_eq!(list.merged_draw_count(), 1);
        let run = merged(&merged(&w(0), &at(6, 3, 1, 0)), &w(12));
        assert_eq!((run.texture, run.sampler, run.flags), (3, 1, 0));
        assert_eq!(run.index_count, 18);
        // W A W B: the untextured draw between two textures does not bridge them.
        let list = DrawList {
            draws: vec![w(0), at(6, 3, 1, 0), w(12), at(18, 4, 1, 0)],
            ..DrawList::default()
        };
        assert_eq!(list.merged_draw_count(), 2);
        // A sampler change of the same texture ends the run too.
        let list = DrawList {
            draws: vec![at(0, 3, 1, 0), w(6), at(12, 3, 0, 0)],
            ..DrawList::default()
        };
        assert_eq!(list.merged_draw_count(), 2);
        // A white draw WITHOUT the flag still ends a textured run.
        let list = DrawList {
            draws: vec![at(0, 3, 1, 0), at(6, WHITE_TEXTURE, 0, 0), at(12, 3, 1, 0)],
            ..DrawList::default()
        };
        assert_eq!(list.merged_draw_count(), 3);
        // Other state still decides: a scissored untextured draw does not join an unscissored run.
        let scissored = Draw {
            flags: DRAW_UNTEXTURED | DRAW_SCISSOR,
            scissor: [0, 0, 4, 4],
            ..w(6)
        };
        let list = DrawList {
            draws: vec![at(0, 3, 1, 0), scissored],
            ..DrawList::default()
        };
        assert_eq!(list.merged_draw_count(), 2);
        // ITEM_UNTEXTURED reads as a normal float through a float texel.
        assert!(f32::from_bits(ITEM_UNTEXTURED).is_normal());
    }

    /// A shared upload copies nothing into the arena, reads back exactly its bytes, holds one
    /// count on the producer's allocation until the list is consumed, and refuses a length that is
    /// not its own.
    #[test]
    fn shared_uploads_copy_nothing_and_release_on_consume() {
        let mut list = DrawList::new(Target::default());
        let px: SharedBytes = std::sync::Arc::new(vec![7u8; 16]);
        list.upload_texture_shared(1, 2, 2, px.clone());
        list.upload_texture(2, 1, 1, &[1, 2, 3, 4]);
        assert_eq!(list.queued_texture_bytes(), (4, 16));
        assert_eq!(std::sync::Arc::strong_count(&px), 2);
        let (shared, len) = list.texture_ops[0].byte_len().unwrap();
        assert_eq!(shared, TextureBytes::Shared { index: 0 });
        assert_eq!(list.texture_data(shared, len), Some(&px[..]));
        assert_eq!(list.texture_data(shared, len - 1), None);
        assert_eq!(
            list.texture_data(TextureBytes::Shared { index: 1 }, len),
            None
        );
        let (arena, len) = list.texture_ops[1].byte_len().unwrap();
        assert_eq!(list.texture_data(arena, len), Some(&[1u8, 2, 3, 4][..]));
        assert_eq!(list.texture_data(arena, len + 1), None);
        assert_eq!(
            list.texture_data(TextureBytes::Arena { offset: u32::MAX }, 4),
            None
        );
        list.consumed();
        assert_eq!(list.queued_texture_bytes(), (0, 0));
        assert_eq!(std::sync::Arc::strong_count(&px), 1);
    }
    #[test]
    fn lower_levels_halve_each_side_down_to_one_texel() {
        let chain: Vec<_> = lower_levels(5, 3).collect();
        assert_eq!(chain, [(1, 2, 1), (2, 1, 1)]);
        assert_eq!(
            lower_levels(8, 1).collect::<Vec<_>>(),
            [(1, 4, 1), (2, 2, 1), (3, 1, 1)]
        );
        assert_eq!(lower_levels(1, 1).count(), 0);
        // Block levels are whole blocks: 20x12 DXT1 is 10x6, 5x3, 2x1 and 1x1 below level 0.
        let dxt1 = LevelFormat::Compressed(CompressedFormat::Dxt1);
        assert_eq!(dxt1.lower_count(20, 12, 48 + 16 + 8 + 8), Some(4));
        assert_eq!(
            dxt1.lower_count(20, 12, 48 + 16),
            Some(2),
            "a chain may end early"
        );
        assert_eq!(dxt1.lower_count(20, 12, 48 + 15), None);
        assert_eq!(dxt1.lower_count(20, 12, 0), None);
        assert_eq!(LevelFormat::Rgba8.lower_count(5, 3, 12), Some(2));
        assert_eq!(LevelFormat::Rgba16f.lower_count(5, 3, 24), Some(2));
        assert_eq!(
            LevelFormat::Rgba8.lower_count(5, 3, 16),
            None,
            "more than the chain"
        );
        assert_eq!(LevelFormat::Rgba8.lower_count(1, 1, 4), None);
    }

    #[test]
    fn redefining_or_freeing_a_texture_drops_its_lower_levels() {
        let mut list = DrawList::default();
        let levels: SharedBytes = vec![0u8; 4].into();
        list.upload_texture(3, 2, 2, &[0; 16]);
        assert!(list.upload_levels(3, 2, 2, LevelFormat::Rgba8, &levels, false));
        assert_eq!(list.texture_levels.get(&3), Some(&4));
        assert_eq!(list.queued_texture_bytes(), (16, 4));
        assert!(!list.upload_levels(4, 4, 4, LevelFormat::Rgba8, &levels, false));
        list.consumed();
        assert_eq!(list.texture_levels.get(&3), Some(&4), "they stay on the GPU");
        for drop in [
            (|l: &mut DrawList| l.upload_texture(3, 2, 2, &[0; 16])) as fn(&mut DrawList),
            |l| l.free_texture(3),
            |l| l.alias_surface(3, 9),
        ] {
            assert!(list.upload_levels(3, 2, 2, LevelFormat::Rgba8, &levels, true));
            drop(&mut list);
            assert!(list.texture_levels.is_empty());
        }
    }
}

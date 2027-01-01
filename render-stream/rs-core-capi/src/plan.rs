//! The Godot applier, in Rust: the former GDScript applier (`rs_applier.gd`, removed in G7gd)'s reconciliation of a RESOLVED state with
//! the receiver's own mirror of what it last sent to the RenderingServer, emitting the same
//! RenderingServer calls in the same order (`ops.rs`) and the same statistics Dictionary
//! (`apply_state()`'s return value, `vt.rs`). The C++ shim executes the calls as ptrcalls.
//!
//! Every rule, ordering and sabotage below is rs_applier.gd's; read its class documentation for
//! the why. What differs is the cost model: rs_applier.gd re-walks the
//! whole resolved state every transaction, this planner visits only what the accepted
//! transactions touched since the last apply (`Touched`, the union of `TxDelta`s), plus the few
//! things whose RenderingServer argument depends on another resource's residency (an item's
//! material RID, `rid` instance parameters). The small resource tables (shaders, materials) are
//! still walked whole. `full_scan` turns every delta shortcut off; the tests hold the two modes'
//! call streams equal over real recordings.
//!
//! Floats are compared as rs_applier.gd compares PackedFloat32Arrays (IEEE `==`: -0 equals 0, NaN
//! never equals itself), and a parameter value as its JSON text compares (bit for bit).

use crate::mm::MmStore;
use crate::ops::{self, Op, OpBuf, RidRef};
use crate::vt::{gd, Vt};
use render_stream_core::apply::dynamic::DynamicMeshes;
use render_stream_core::apply::payloads::MeshGeometry;
use render_stream_core::apply::programs::{
    process_switch_decls, process_switch_values_from_decls, process_switches_fit,
    shared_process_switches, unset_switch_arrays, write_process_switches, ProcessSwitchDecl,
    ProcessSwitchValues,
};
use render_stream_core::delivery::DeliveryPrefs;
use render_stream_core::payload::{self, MeshPayload, TexturePayload};
use render_stream_core::state::*;
use std::collections::{BTreeMap, BTreeSet, HashMap};

mod apply;
mod geometry;
mod globals;
mod image;
mod materials;
mod items;
mod root_view;
mod static_background;
mod static_particles;
mod stats;
pub use root_view::FoundRootView;
use stats::*;

/// `texture_for`'s reason for an image awaiting its ASTC variant.
const TEXTURE_AWAITED: &str = "texture-awaited";

/// RS_RECEIVER_SABOTAGE values the applier implements (receiver.gd keeps the I/O ones).
#[derive(Clone, Copy, Default, Debug, PartialEq, Eq)]
pub struct Sabotage {
    pub reupload: bool,
    pub ignore_clip: bool,
    pub clip_before_clear: bool,
    pub drop_msdf: bool,
    pub ignore_set_transform: bool,
    pub ignore_clip_ignore: bool,
    pub ignore_nine_patch_axis: bool,
    pub drop_mesh_surface: bool,
    pub stale_mesh: bool,
    pub refuse_canvas_texture: bool,
    pub ignore_material: bool,
    pub ignore_canvas_modulate: bool,
    pub stale_param: bool,
    pub stale_texture: bool,
    pub ignore_canvas_stacking: bool,
    /// P3-ST: a back-buffer copy before every screen-reading item (`canvas_item_set_copy_to_backbuffer`
    /// on each item whose own material's shader uses `screen_texture`) -- the copy taken at the
    /// wrong time; GLES3 takes one per canvas, before the first reader.
    pub screen_copy_per_reader: bool,
    /// P3-VX: every `varying` of a shader's code made `flat` before `shader_set_code`
    /// (`render_stream_core::apply::programs::flat_varyings`): vertex outputs not interpolated.
    pub vertex_flat_varyings: bool,
    /// CG1: never issue `canvas_item_set_canvas_group_mode`, so
    /// a group owner draws as a plain item (its children unclipped, nothing composited).
    pub drop_canvas_group: bool,
    /// CG1: issue every wire `copy_to_backbuffer` with `Rect2()` (the rect dropped), so the
    /// engine copies the whole target instead of the region.
    pub full_backbuffer_copy: bool,
    /// P3-TM: the host's shader time is ignored: every `TIME` reads 0.
    pub shader_time_frozen: bool,
    /// `canvas2d`: a global that changes keeps its first value in Godot.
    pub skip_global_set: bool,
    /// PM2: the pre-PM2 planner -- every `add_multimesh` is counted undrawn
    /// (`multimesh_commands_undrawn`, `multimesh-undrawn`) and no multimesh is made.
    pub undrawn_multimesh: bool,
    /// UIT: never issue `canvas_item_set_use_identity_transform`, so a global-coordinate
    /// `CPUParticles2D` draws through its ancestors' transform a second time (the pre-UIT
    /// receiver).
    pub ignore_identity_transform: bool,
    /// PM6a: the pre-PM6 planner -- every `add_particles` is counted undrawn
    /// (`particles_commands_undrawn`, `particles-undrawn`) and no emitter is made.
    pub undrawn_particles: bool,
    /// Keep every emitter and process operation, omitting only canvas particle draws.
    pub undrawn_particle_items: bool,
    /// PM6a: the emitters are replayed but `particle_emits` is ignored (no `particles_emit`).
    pub ignore_particle_emits: bool,
    /// PM6a: the emitters are replayed but `particles_restart` is never issued.
    pub drop_particles_restart: bool,
    /// PFB: a particles material's colours are set as the wire gives them, whatever the host's
    /// rendering method (the pre-PFB receiver).
    pub gl_particle_colors: bool,
    /// PSE: a `particles` shader's code is set as the wire gives it on a gl_compatibility
    /// receiver, `emit_subparticle` calls and all (the pre-PSE receiver: GLES3 fails to compile a
    /// RendererRD host's sub-emitter code, so its emitters draw nothing).
    pub no_subparticle_stub: bool,
    /// Keep the shared process shader and its switch uniforms on GLES3.
    pub no_process_variants: bool,
    /// Hand Godot each ASTC body one block short, so `Image.create_from_data` refuses it.
    pub short_astc_image: bool,
}

impl Sabotage {
    pub fn parse(name: &str) -> Sabotage {
        let mut s = Sabotage::default();
        match name {
            "reupload" => s.reupload = true,
            "ignore-clip" => s.ignore_clip = true,
            "clip-before-clear" => s.clip_before_clear = true,
            "drop-msdf" => s.drop_msdf = true,
            "ignore-set-transform" => s.ignore_set_transform = true,
            "ignore-clip-ignore" => s.ignore_clip_ignore = true,
            "ignore-nine-patch-axis" => s.ignore_nine_patch_axis = true,
            "drop-mesh-surface" => s.drop_mesh_surface = true,
            "stale-mesh" => s.stale_mesh = true,
            "refuse-canvas-texture" => s.refuse_canvas_texture = true,
            "ignore-material" => s.ignore_material = true,
            "ignore-canvas-modulate" => s.ignore_canvas_modulate = true,
            "stale-param" => s.stale_param = true,
            "stale-texture" => s.stale_texture = true,
            "ignore-canvas-stacking" => s.ignore_canvas_stacking = true,
            "screen-copy-per-reader" => s.screen_copy_per_reader = true,
            "vertex-flat-varyings" => s.vertex_flat_varyings = true,
            "drop-canvas-group" => s.drop_canvas_group = true,
            "full-backbuffer-copy" => s.full_backbuffer_copy = true,
            "shader-time-frozen" => s.shader_time_frozen = true,
            "skip-global-set" => s.skip_global_set = true,
            "undrawn-multimesh" => s.undrawn_multimesh = true,
            "ignore-identity-transform" => s.ignore_identity_transform = true,
            "undrawn-particles" => s.undrawn_particles = true,
            "undrawn-particle-items" => s.undrawn_particle_items = true,
            "ignore-particle-emits" => s.ignore_particle_emits = true,
            "drop-particles-restart" => s.drop_particles_restart = true,
            "gl-particle-colors" => s.gl_particle_colors = true,
            "no-subparticle-stub" => s.no_subparticle_stub = true,
            "no-process-variants" => s.no_process_variants = true,
            "short-astc-image" => s.short_astc_image = true,
            _ => {}
        }
        s
    }
}

/// What the transactions accepted since the last apply touched (the union of their `TxDelta`s:
/// upserted and removed ids alike).
#[derive(Default, Debug, Clone)]
pub struct Touched {
    pub canvases: BTreeSet<Id>,
    pub items: BTreeSet<Id>,
    pub textures: BTreeSet<Id>,
    pub meshes: BTreeSet<Id>,
    pub shaders: BTreeSet<Id>,
    pub materials: BTreeSet<Id>,
    /// PM2: /11 multimesh entries carried or removed.
    pub multimeshes: BTreeSet<Id>,
    /// PM6a: /12 particles entries carried or removed.
    pub particles: BTreeSet<Id>,
}

impl Touched {
    pub fn merge(&mut self, d: &TxDelta) {
        self.canvases
            .extend(d.canvases_upserted.iter().chain(&d.canvases_removed));
        self.items
            .extend(d.items_upserted.iter().chain(&d.items_removed));
        self.textures
            .extend(d.textures_upserted.iter().chain(&d.textures_removed));
        self.meshes
            .extend(d.meshes_upserted.iter().chain(&d.meshes_removed));
        self.shaders
            .extend(d.shaders_upserted.iter().chain(&d.shaders_removed));
        self.materials
            .extend(d.materials_upserted.iter().chain(&d.materials_removed));
        self.multimeshes
            .extend(d.multimeshes_upserted.iter().chain(&d.multimeshes_removed));
        self.particles
            .extend(d.particles_upserted.iter().chain(&d.particles_removed));
    }
    pub fn clear(&mut self) {
        *self = Touched::default();
    }
}

/// A withheld shader's code from the operator-local library (RsResourceCache.library_code()).
#[derive(Clone, Debug)]
pub enum Library {
    Ok(String),
    Missing(String),
}

/// The payloads one apply may read: provided (verified, decodable) raw payloads by hash, and the
/// library results by hash text.
pub struct Payloads<'a> {
    pub provided: &'a HashMap<Hash, Vec<u8>>,
    pub library: &'a HashMap<String, Library>,
    /// W11d: the newest body of every /11 dynamic mesh surface
    /// (`Core`'s, ingested at accept); empty below /11.
    pub dynamic: &'a DynamicMeshes,
    /// PM2: the newest buffer of every `ok` /11 multimesh (`Core`'s, ingested at accept).
    pub multimeshes: &'a MmStore,
    /// PM6a: the `particle_emits` of every transaction accepted since the last apply, in accept
    /// and list order (`Core`'s, copied at accept); empty below /12.
    pub particle_emits: &'a [ParticleEmit],
}

/// Fallible reads finish before any planner state changes. Payload bytes stay borrowed and each
/// upload is decoded once; empty maps allocate nothing on an apply without uploads.
#[derive(Default)]
struct Prepared<'a> {
    textures: BTreeMap<Id, TexturePayload<'a>>,
    meshes: BTreeMap<(Id, usize), MeshPayload<'a>>,
    shaders: BTreeMap<Id, &'a str>,
}

impl Payloads<'_> {
    fn texture(&self, h: &Hash) -> Result<TexturePayload<'_>, String> {
        let bytes = self.provided.get(h).ok_or_else(|| missing(h))?;
        payload::decode_texture(bytes)
            .map_err(|e| format!("resource-invalid: {} {}", h.to_hex(), e))
    }
    /// a `uastc` variant's KTX2, checked
    /// against its entry's shape (`ktx2-shape`; the transcode is the engine's), as a
    /// TexturePayload whose `format` is "KTX2" and whose `data` is the whole file: the executor
    /// hands it to `Image.load_ktx_from_buffer` (D14) instead of `Image.create_from_data`.
    fn ktx2(&self, h: &Hash, e: &Texture) -> Result<TexturePayload<'_>, String> {
        let bytes = self.provided.get(h).ok_or_else(|| missing(h))?;
        let k = payload::decode_ktx2(bytes)
            .map_err(|e| format!("resource-invalid: {} {}", h.to_hex(), e))?;
        payload::check_ktx2_shape(&k, "uastc", e.width, e.height, e.mipmaps)
            .map_err(|e| format!("resource-invalid: {} {}", h.to_hex(), e))?;
        Ok(TexturePayload {
            format: "KTX2".to_string(),
            width: k.width,
            height: k.height,
            mipmaps: k.levels > 1,
            data: bytes,
        })
    }
    fn mesh(&self, h: &Hash) -> Result<MeshPayload<'_>, String> {
        let bytes = self.provided.get(h).ok_or_else(|| missing(h))?;
        payload::decode_mesh(bytes).map_err(|e| format!("resource-invalid: {} {}", h.to_hex(), e))
    }
    fn shader(&self, h: &Hash) -> Result<&str, String> {
        let bytes = self.provided.get(h).ok_or_else(|| missing(h))?;
        payload::decode_shader(bytes)
            .map(|p| p.code)
            .map_err(|e| format!("resource-invalid: {} {}", h.to_hex(), e))
    }
}

/// The image operands of a texture op: format, width, height, mipmaps, bytes less `short`.
fn image_operands(ops: &mut OpBuf, p: &TexturePayload, short: usize) {
    ops.u(image_format(&p.format) as u32);
    ops.i64(p.width);
    ops.i64(p.height);
    ops.b(p.mipmaps);
    ops.bytes(&p.data[..p.data.len() - short]);
}

fn missing(h: &Hash) -> String {
    format!(
        "resource-unavailable: payload {} was not provided before apply",
        h.to_hex()
    )
}

/// G8ku: the image-format code of a KTX2 payload in a texture op (rs_core_ext.cpp make_image calls
/// `Image.load_ktx_from_buffer` for it). Outside Godot's `Image.Format` range (0..38).
pub const KTX2_FORMAT: i32 = 1000;

/// `IMAGE_FORMATS` (rs_texture_payload.gd): Image.Format for the six permitted formats and, from
/// /8, the eight float formats (G8f, `core/io/image.h:75-114`), and from /9 the block formats a
/// `block` variant may carry (G8kp: the payload decoder admits them only at /9), else -1
/// (make_image() returns null).
fn image_format(name: &str) -> i32 {
    match name {
        "DXT1" => 17,
        "DXT3" => 18,
        "DXT5" => 19,
        "RGTC_R" => 20,
        "RGTC_RG" => 21,
        "BPTC_RGBA" => 22,
        "ETC" => 25,
        "ETC2_R11" => 26,
        "ETC2_R11S" => 27,
        "ETC2_RG11" => 28,
        "ETC2_RG11S" => 29,
        "ETC2_RGB8" => 30,
        "ETC2_RGBA8" => 31,
        "ETC2_RGB8A1" => 32,
        "ASTC_4x4" => 35,
        "ASTC_8x8" => 37,
        "L8" => 0,
        "LA8" => 1,
        "R8" => 2,
        "RG8" => 3,
        "RGB8" => 4,
        "RGBA8" => 5,
        "RF" => 8,
        "RGF" => 9,
        "RGBF" => 10,
        "RGBAF" => 11,
        "RH" => 12,
        "RGH" => 13,
        "RGBH" => 14,
        "RGBAH" => 15,
        // G8ku: not an Image.Format: the executor transcodes the KTX2 file in `data` (KTX2_FORMAT).
        "KTX2" => KTX2_FORMAT,
        _ => -1,
    }
}

fn filter_index(f: Filter) -> u32 {
    Filter::ALL.iter().position(|x| *x == f).unwrap() as u32
}
fn repeat_index(r: Repeat) -> u32 {
    Repeat::ALL.iter().position(|x| *x == r).unwrap() as u32
}
fn axis_index(a: Axis) -> u32 {
    match a {
        Axis::Stretch => 0,
        Axis::Tile => 1,
        Axis::TileFit => 2,
    }
}
fn primitive_index(p: Primitive) -> u32 {
    Primitive::ALL.iter().position(|x| *x == p).unwrap() as u32
}

const WHITE: [f32; 4] = [1.0, 1.0, 1.0, 1.0];
const IDENTITY: [f32; 6] = [1.0, 0.0, 0.0, 1.0, 0.0, 0.0];

/// PackedFloat32Array `==`.
#[inline]
fn feq(a: &[f32], b: &[f32]) -> bool {
    a.len() == b.len() && a.iter().zip(b).all(|(x, y)| x == y)
}

/// Bit-for-bit, as the wire compares block floats (so a NaN margin is not re-issued every apply).
fn canvas_group_eq(a: &Option<CanvasGroup>, b: &Option<CanvasGroup>) -> bool {
    match (a, b) {
        (None, None) => true,
        (Some(x), Some(y)) => {
            x.mode == y.mode
                && x.clear_margin.to_bits() == y.clear_margin.to_bits()
                && x.fit_empty == y.fit_empty
                && x.fit_margin.to_bits() == y.fit_margin.to_bits()
                && x.blur_mipmaps == y.blur_mipmaps
        }
        _ => false,
    }
}

fn rect_bits_eq(a: &Option<[f32; 4]>, b: &Option<[f32; 4]>) -> bool {
    match (a, b) {
        (None, None) => true,
        (Some(x), Some(y)) => x.iter().zip(y).all(|(p, q)| p.to_bits() == q.to_bits()),
        _ => false,
    }
}

// ----------------------------------------------------------------------------------- mirror

#[derive(Clone, Copy, PartialEq, Eq, PartialOrd, Ord, Debug)]
enum Container {
    Canvas(Id),
    Item(Id),
}

fn container_of(p: &Option<Parent>) -> Option<Container> {
    p.map(|p| match p.kind {
        ParentKind::Canvas => Container::Canvas(p.id),
        ParentKind::Item => Container::Item(p.id),
    })
}

#[derive(Debug)]
struct CanvasM {
    rid: RidRef,
    owned: bool,
    children: Vec<Id>,
    attached: bool,
    layer: i64,
    sublayer: i64,
    xform: [f32; 6],
    modulate: [f32; 4],
}

#[derive(Clone, Debug, PartialEq)]
enum ParamKey {
    /// `rid`: the serial of the texture RID last sent (0 for RID()).
    Rid(u64),
    /// Anything else: the type and the resolved value, compared bit for bit.
    Val(VariantType, ParamBits),
}

#[derive(Clone, Debug, PartialEq)]
enum ParamBits {
    Nil,
    Tex(Id),
    Nums(Vec<u64>, u32),
}

fn param_bits(v: &ParamValue) -> ParamBits {
    match v {
        ParamValue::Nil => ParamBits::Nil,
        ParamValue::Tex(id) => ParamBits::Tex(*id),
        ParamValue::Scalar(x) => ParamBits::Nums(vec![x.to_bits()], 0),
        ParamValue::Flat(xs) => ParamBits::Nums(xs.iter().map(|x| x.to_bits()).collect(), 1),
        ParamValue::Nested { components, values } => {
            ParamBits::Nums(values.iter().map(|x| x.to_bits()).collect(), 2 + components)
        }
    }
}

#[derive(Debug)]
struct ItemM {
    handle: u32,
    parent: Option<Container>,
    children: Vec<Id>,
    xform: [f32; 6],
    modulate: [f32; 4],
    self_modulate: [f32; 4],
    custom_rect_floats: [f32; 4],
    custom_rect: bool,
    visible: bool,
    clip: bool,
    visibility_layer: i64,
    z_index: i64,
    z_relative: bool,
    behind: bool,
    draw_index: i64,
    texture_filter: Filter,
    texture_repeat: Repeat,
    content_version: i64,
    material_wire: Option<Id>,
    material_rid: Option<u32>,
    /// The back-buffer copy this receiver last set on the item (`None`: disabled): the wire's
    /// /10 `copy_to_backbuffer`, or the `screen-copy-per-reader` sabotage's `Rect2()` copy.
    copy_to_backbuffer: Option<[f32; 4]>,
    /// The /10 canvas-group state this receiver last set on the item (`None`: disabled).
    canvas_group: Option<CanvasGroup>,
    /// UIT: the /11 `use_identity_transform` this receiver last set on the item (RS default false).
    use_identity_transform: bool,
    /// the effective material reads the screen but
    /// is refused, so the item's own commands are not replayed.
    screen_skip: bool,
    use_parent_material: bool,
    instance_params: Vec<(Box<str>, ParamKey)>,
    /// G8kf: the textures whose draw commands this item's last replay skipped as undrawable
    /// (`unsupported-texture`), mirrored in `Planner::skipped_items`.
    skipped_tex: Vec<Id>,
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
enum TexKind {
    Image,
    Placeholder,
    Canvas,
}

/// A CanvasTexture's channels, at Godot's `CanvasTextureChannel` numbers: diffuse, normal, specular.
const CHANNELS: usize = 3;

/// The texture ids a canvas texture's channels name. Maps exist only under `canvas2d`.
fn canvas_channels(ct: &CanvasTexture) -> [Option<Id>; CHANNELS] {
    let maps = ct.maps.unwrap_or(CanvasMaps {
        normal: None,
        specular: None,
        specular_shininess: [1.0; 4],
    });
    [ct.diffuse, maps.normal, maps.specular]
}

/// What the last binding of a CanvasTexture set.
#[derive(Clone, Copy, Debug)]
struct CanvasBound {
    /// Per channel, the serial of the texture RID bound (0: none, or `RID()`).
    serials: [u64; CHANNELS],
    /// Per channel, the texture id bound, mirrored in `canvas_channel_users`.
    images: [Option<Id>; CHANNELS],
    /// The bits of the specular red, green, blue and shininess.
    shading: [u32; 4],
}

/// What Godot creates a CanvasTexture with.
impl Default for CanvasBound {
    fn default() -> CanvasBound {
        CanvasBound {
            serials: [0; CHANNELS],
            images: [None; CHANNELS],
            shading: [1.0f32.to_bits(); 4],
        }
    }
}

#[derive(Debug)]
struct TexM {
    handle: u32,
    serial: u64,
    kind: TexKind,
    hash: Option<Hash>,
    format: Box<str>,
    width: i64,
    height: i64,
    mipmaps: bool,
    canvas_version: i64,
    /// P3-CT: what a CanvasTexture was last bound to.
    bound: CanvasBound,
    /// G8ku (D6 `keep`): the entry version the resident image was uploaded for.
    version: i64,
    /// The size the Godot texture draws at: its image's after a create or replace (Godot starts
    /// a new texture without an override, and `texture_replace` takes the replacement's), kept by
    /// an update, and the last `texture_set_size_override` (render-stream.md "Textures and variants").
    logical: [i64; 2],
    /// What the entry of an image declared for the content it holds.
    shape: Option<ImageShape>,
}

/// Brings a resident image's Godot size to the entry's logical size. Godot cannot clear an
/// override, so a removed one is set back to the payload's size, which is what `want` then is.
impl TexM {
    /// Whether this resident image draws entry `e`, which selects `hash`, as it is. Godot caches a
    /// texture's size on its first draw and reads no later override, so another logical size
    /// needs a new upload.
    fn holds(&self, delivery: &DeliveryPrefs, e: &Texture, hash: Hash) -> bool {
        self.kind == TexKind::Image
            && self.logical == e.logical_size()
            && (self.hash == Some(hash)
                || self.hash.is_some_and(|r| delivery.keeps(e, r, self.version)))
    }
}

fn sync_logical_size(ops: &mut OpBuf, t: &mut TexM, want: [i64; 2]) {
    if t.logical == want {
        return;
    }
    ops.op(Op::TextureSetSizeOverride, 1);
    ops.rid(RidRef::Texture(t.handle));
    ops.u(want[0] as u32);
    ops.u(want[1] as u32);
    t.logical = want;
}

#[derive(Clone, Debug, PartialEq)]
struct Layout {
    primitive: Primitive,
    format: i64,
    vertex_count: i64,
    index_count: i64,
    lens: [usize; 4],
    aabb: [u32; 6],
    uv_scale: [u32; 4],
}

fn layout_of(p: &MeshPayload) -> Layout {
    Layout {
        primitive: p.primitive,
        format: p.format,
        vertex_count: p.vertex_count,
        index_count: p.index_count,
        lens: [
            p.vertex_data.len(),
            p.attribute_data.len(),
            p.skin_data.len(),
            p.index_data.len(),
        ],
        aabb: p.aabb.map(f32::to_bits),
        uv_scale: p.uv_scale.map(f32::to_bits),
    }
}

/// W11d: a dynamic body's layout, as `layout_of` gives a hashed surface's.
fn layout_of_geometry(g: &MeshGeometry) -> Layout {
    let l = &g.layout;
    Layout {
        primitive: l.primitive,
        format: l.format,
        vertex_count: l.vertex_count as i64,
        index_count: l.index_count as i64,
        lens: l.buffer_bytes,
        aabb: l.aabb_bits,
        uv_scale: l.uv_scale_bits,
    }
}

/// One surface as last built: what `cache.decoded(hash)` gives rs_applier.gd.
#[derive(Clone, Debug)]
struct SurfaceBytes {
    layout: Layout,
    aabb: [f32; 6],
    uv_scale: [f32; 4],
    bufs: [Vec<u8>; 4],
}

impl SurfaceBytes {
    fn of(p: &MeshPayload) -> SurfaceBytes {
        SurfaceBytes {
            layout: layout_of(p),
            aabb: p.aabb,
            uv_scale: p.uv_scale,
            bufs: [
                p.vertex_data.to_vec(),
                p.attribute_data.to_vec(),
                p.skin_data.to_vec(),
                p.index_data.to_vec(),
            ],
        }
    }
    fn data_bytes(&self) -> i64 {
        self.bufs.iter().map(|b| b.len() as i64).sum()
    }
}

#[derive(Debug)]
struct MeshM {
    handle: u32,
    hashes: Vec<Hash>,
    layouts: Vec<Layout>,
    surfaces: Vec<SurfaceBytes>,
    custom_aabb: Option<[f32; 6]>,
    /// W11d: a /11 dynamic mesh's body serials as built or last region-updated
    /// (`DynMesh::serials`); empty for a mesh built from hashed surfaces. Its `hashes` and
    /// `surfaces` are empty: the bodies stay in `Core`'s `DynamicMeshes`.
    serials: Vec<u64>,
    /// W11d: a dynamic mesh's index bytes per surface as built (an index change rebuilds: Godot
    /// has no index region upload that resizes, and the rule is W11c's).
    index_bytes: Vec<Vec<u8>>,
}

/// PM2: one resident multimesh as last sent to the RenderingServer (GLES3's model of it).
#[derive(Debug)]
struct MultimeshM {
    /// In the mesh table (`RidRef::Multimesh`).
    handle: u32,
    /// (instances, colors, custom) of the last `multimesh_allocate_data`; None before the first.
    shape: Option<(i64, bool, bool)>,
    /// The mesh handle last set (None: `RID()`).
    mesh: Option<u32>,
    aabb: [f32; 6],
    visible: i64,
    /// The `MmStore` serial of the buffer last set (0: none).
    serial: u64,
}

/// PM6a: one resident /12 emitter as last sent to the RenderingServer.
#[derive(Debug)]
struct ParticlesM {
    /// In the mesh table (`RidRef::Particles`).
    handle: u32,
    /// The entry as last configured (None: just created, so every setter is sent once).
    last: Option<Particles>,
    playback: static_particles::Playback,
    /// A live emit can disable automatic emission until the next emitting setter.
    emitted_manually: bool,
    /// Process time stays pending in the renderer until a draw consumes it.
    may_have_pending_request: bool,
    /// The process material handle last set (None: `RID()`).
    material: Option<u32>,
    /// One slot per draw pass: the mesh handle last set (None: `RID()`).
    passes: Vec<Option<u32>>,
    /// The subemitter handle last set (None: `RID()`).
    sub: Option<u32>,
    /// The entry's `restarts` and `process_requests` counters as last applied.
    restarts: i64,
    process_requests: i64,
}

#[derive(Debug)]
struct ShaderM {
    handle: u32,
    hash: Option<Hash>,
    /// The built-in canvas material whose local text was sent, under `parameters_only`.
    template: Option<Builtin>,
    /// "<name>/<index>" -> (name, index, texture serial), in insertion order.
    defaults: Vec<(String, Box<str>, i64, u64)>,
    /// Rewritten process code, retained only for GLES3 shaders with sampler switches.
    process_code: Option<String>,
    /// Owned declarations whose source ranges address the retained rewritten process code.
    process_switches: Vec<ProcessSwitchDecl>,
}

/// A process shader and the sampler switches its variant allows.
type ProcessVariantKey = (Id, ProcessSwitchValues);

struct ProcessVariantM {
    handle: u32,
    refs: usize,
}

#[derive(Debug)]
struct MaterialM {
    handle: u32,
    shader: Option<u32>,
    params: Vec<(Box<str>, ParamKey)>,
    process_variant: Option<ProcessVariantKey>,
}

/// What one item names (for residency): its commands' textures and `rid` instance parameters, its
/// add_mesh meshes and its own material.
#[derive(Clone, Default, Debug, PartialEq)]
struct Named {
    textures: Vec<Id>,
    meshes: Vec<Id>,
    /// PM2: the multimeshes its `add_multimesh` commands name.
    multimeshes: Vec<Id>,
    /// PM6a: the emitters its `add_particles` commands name.
    particles: Vec<Id>,
    material: Option<Id>,
    rid_params: bool,
}

fn named_of(item: &Item) -> Named {
    let mut n = Named::default();
    for c in &item.commands.list {
        if let Some(t) = c.tex() {
            n.textures.push(t);
        }
        if let Command::Mesh { mesh, .. } = c {
            n.meshes.push(*mesh);
        }
        if let Command::Multimesh { multimesh, .. } = c {
            n.multimeshes.push(*multimesh);
        }
        if let Command::Particles { particles, .. } = c {
            n.particles.push(*particles);
        }
    }
    for p in &item.instance_params {
        if p.ty == VariantType::Rid {
            if let ParamValue::Tex(t) = p.value {
                n.textures.push(t);
                n.rid_params = true;
            }
        }
    }
    n.material = item.material;
    n.textures.sort_unstable();
    n.textures.dedup();
    n.meshes.sort_unstable();
    n.meshes.dedup();
    n.multimeshes.sort_unstable();
    n.multimeshes.dedup();
    n.particles.sort_unstable();
    n.particles.dedup();
    n
}

/// The naming change the touched items make, before it is committed.
#[derive(Default)]
struct Sync {
    items: Vec<(Id, Option<Named>)>,
    tex: HashMap<Id, i64>,
    mesh: HashMap<Id, i64>,
    mat: HashMap<Id, i64>,
    mm: HashMap<Id, i64>,
    pt: HashMap<Id, i64>,
}

/// What needed() returns: payload hashes in rs_applier.gd's order, and which are meshes and
/// shaders; plus (Rust only) the `withheld` shader hashes whose library code the apply needs.
#[derive(Default, Debug, Clone)]
pub struct Needed {
    pub hashes: Vec<Hash>,
    pub texture_ids: Vec<Id>,
    pub mesh_hashes: Vec<Hash>,
    pub shader_hashes: Vec<Hash>,
    /// G8ku: the hashes D3 chose a `uastc` variant for (KTX2 payloads, `<hash>.ktx2` on disk).
    pub ktx2_hashes: Vec<Hash>,
    /// Every variant chosen (`DeliveryPrefs::checks_body`) whose body has to match its entry before an upload.
    pub variant_hashes: Vec<Hash>,
    pub library: Vec<String>,
}

/// One apply's counters, for the stats Dictionary.
#[derive(Default)]
struct Counters {
    created: i64,
    freed: i64,
    reparented: i64,
    replayed: i64,
    msdf: i64,
    geometry: i64,
    mesh_commands: i64,
    skipped: i64,
    skipped_mesh: i64,
    tex_created: i64,
    tex_updated: i64,
    tex_replaced: i64,
    tex_freed: i64,
    upload_bytes: i64,
    meshes_created: i64,
    meshes_rebuilt: i64,
    meshes_freed: i64,
    surface_updates: i64,
    mesh_upload_bytes: i64,
    /// /11: named dynamic meshes left undrawn this transaction because a surface's body was never
    /// ingested (W11d draws every other one from `Core`'s `DynamicMeshes`).
    meshes_dynamic_undrawn: i64,
    /// /11 (PM1): `add_multimesh` commands left undrawn (typed `multimesh-undrawn`) until PM2
    /// re-issues multimeshes.
    multimesh_commands_undrawn: i64,
    /// /12 (PM5): `add_particles` commands left undrawn (typed
    /// `particles-undrawn`) until PM6 replays the emitters; a stats key only when non-zero.
    particles_commands_undrawn: i64,
    /// PM2: `multimesh_resources`, written only when one
    /// is non-zero (so every stream without a multimesh keeps its stats byte-identical).
    mm_created: i64,
    mm_freed: i64,
    mm_allocations: i64,
    mm_mesh_sets: i64,
    mm_aabb_sets: i64,
    mm_visible_sets: i64,
    mm_buffer_sets: i64,
    mm_buffer_bytes: i64,
    multimesh_commands: i64,
    skipped_multimesh_commands: i64,
    /// PM6a: `particles_resources`, written only when one
    /// is non-zero (every stream without an emitter keeps its stats byte-identical).
    pt_created: i64,
    pt_freed: i64,
    pt_setters: i64,
    pt_trails_skipped: i64,
    pt_seed_sets: i64,
    pt_material_sets: i64,
    pt_draw_pass_sets: i64,
    pt_subemitter_sets: i64,
    pt_restarts: i64,
    pt_process_requests: i64,
    pt_emits: i64,
    pt_emits_dropped: i64,
    /// FOG-T: emitters whose process shader is the synthetic placeholder (an engine assigns the
    /// PPM shader outside `get_rid()`); the GL receiver cannot reconstruct the RD-only process
    /// shader, so they are not drawn.
    pt_synthetic_skipped: i64,
    particles_commands: i64,
    skipped_particles_commands: i64,
    /// PFB: particles material `color` parameters set linearized (a RendererRD host's colours on
    /// a gl_compatibility receiver).
    particle_colors_linearized: i64,
    /// PSE: `particles` shaders whose `emit_subparticle` calls were stubbed (gl_compatibility).
    shaders_subparticles_stubbed: i64,
    process_variants_created: i64,
    process_variants_freed: i64,
    /// Per-apply created minus freed; the receiver sums these deltas into the resident count.
    process_variants_resident: i64,
    // material_resources, in rs_applier.gd's key order
    shaders_created: i64,
    shader_code_sets: i64,
    shaders_freed: i64,
    default_texture_sets: i64,
    materials_created: i64,
    materials_freed: i64,
    material_shader_sets: i64,
    param_sets: i64,
    instance_param_sets: i64,
    material_sets: i64,
    use_parent_material_sets: i64,
    modulate_sets: i64,
    canvases_created: i64,
    canvas_attach: i64,
    canvas_stacking_sets: i64,
    /// CG1: `canvas_item_set_canvas_group_mode` and `canvas_item_set_copy_to_backbuffer` calls.
    canvas_group_sets: i64,
    backbuffer_copy_sets: i64,
}

struct Upload {
    id: Id,
    hash: Option<Hash>,
    op: &'static str,
    data_bytes: i64,
    /// the encoding chosen (`decoded` or `block`), written
    /// to `uploads[]` at /9 only, so every older stream's report is unchanged.
    encoding: Option<&'static str>,
}

struct MeshUpload {
    id: Id,
    op: &'static str,
    surfaces: Vec<i64>,
    buffers: Vec<&'static str>,
    bytes: i64,
}

/// Evidence rows are optional; counting an upload never constructs its arrays in summary mode.
struct MeshUploadRows {
    count: usize,
    rows: Option<Vec<MeshUpload>>,
}

impl MeshUploadRows {
    fn new(summary: bool) -> Self {
        Self {
            count: 0,
            rows: (!summary).then(Vec::new),
        }
    }

    fn push(&mut self, row: impl FnOnce() -> MeshUpload) {
        self.count += 1;
        if let Some(rows) = &mut self.rows {
            rows.push(row());
        }
    }
}

struct UnsupportedCommand {
    item: Id,
    name: String,
    reason: &'static str,
}

struct SkippedShader {
    id: Id,
    hash: String,
    reason: &'static str,
    detail: String,
}

/// `canvas2d`: a map bound as the engine's default because this receiver has no RID for it.
struct DefaultMap {
    /// The canvas texture.
    texture: Id,
    /// `normal` or `specular`.
    map: &'static str,
}

// ----------------------------------------------------------------------------------- planner

#[derive(Default)]
pub struct Planner {
    /// rigid3d 3: the meshes and textures of the drawn picture's world, set by its apply.
    pub drawn_world: Vec<Hash>,
    /// Fixed before the first session. Neither regular nor process shaders get a RID.
    pub(crate) parameters_only: bool,
    pub sab: Sabotage,
    pub skip_readers: Option<Box<crate::skip_readers::SkipReaders>>,
    pub skip_viewport: [i32; 4],
    withheld_fills: render_stream_core::apply::occlusion::WithheldFills,
    pub skip_cull_mask: u32,
    /// `canvas2d`: the root view the receiver's viewport has from this session; `None` without the
    /// grant.
    root_view: Option<render_stream_core::state::RootView>,
    found_root_view: Option<FoundRootView>,
    pub ablation: Option<crate::ablation::NativeAblation>,
    pub ablation_error: Option<String>,
    pub policy: render_stream_core::apply::RenderPolicy,
    pub pinned_shader_time: Option<f64>,
    pub static_particles: bool,
    pub(crate) background: Option<Box<static_background::Background>>,
    /// Monotonic seconds at apply, supplied by the receiver.
    pub particle_time: f64,
    /// Turns every delta shortcut off (rs_applier.gd's O(state) walk), for the equivalence tests.
    pub full_scan: bool,
    /// Counts replace upload evidence arrays in apply results; drawing is unchanged.
    pub summary_uploads: bool,
    /// MRA sabotage `mra-skip-changed` (`rs-core-capi-check recordings`): per apply, the lowest-id
    /// resident material an applied transaction upserted is dropped from the material walk.
    pub mra_skip_changed: bool,
    pub rs_calls: i64,
    pub created_rids: i64,
    pub freed_by_apply: i64,
    pub disposed_frees: i64,
    pub touched: Touched,
    /// which payload of an ok image texture is fetched and
    /// uploaded. The default is `decoded` alone, exactly the base hash, as before /9.
    pub delivery: DeliveryPrefs,
    /// PFB: the receiver renders with gl_compatibility
    /// (the adapter sets it from `RenderingServer.get_current_rendering_method()`), which uploads
    /// a particles material's colour uniforms as given.
    pub gl_compatibility: bool,
    /// PFB: the session's host linearizes a particles material's colour uniforms
    /// (`render_stream_core::apply::particles::host_linearizes_particle_colors` of its
    /// `engine.rendering_method`). With [`Planner::gl_compatibility`], the planner sets a
    /// `particles` shader's material `color` parameters as the host's shader read them.
    pub host_linear_colors: bool,
    canvases: BTreeMap<Id, CanvasM>,
    items: BTreeMap<Id, ItemM>,
    // Local transforms are a separate layer. ItemM always describes the latest host apply.
    movement_items: BTreeMap<Id, bool>,
    pub(crate) movement_textures_changed: bool,
    textures: BTreeMap<Id, TexM>,
    meshes: BTreeMap<Id, MeshM>,
    shaders: BTreeMap<Id, ShaderM>,
    materials: BTreeMap<Id, MaterialM>,
    process_variants: BTreeMap<ProcessVariantKey, ProcessVariantM>,
    /// PM2: the resident multimeshes (named `ok` /11 entries).
    multimeshes: BTreeMap<Id, MultimeshM>,
    /// PM6a: the resident emitters (named `ok` /12 entries and their `ok` subemitters).
    particles: BTreeMap<Id, ParticlesM>,
    particle_clocks: BTreeMap<Id, static_particles::BurstClock>,
    /// FOG-T: the shaders whose code is the synthetic process-shader placeholder (an engine whose
    /// ParticleProcessMaterial assigns its shader outside `get_rid()`); the GL receivers cannot
    /// reconstruct the RD-only process shader from it, so the emitters that name it are not drawn.
    synthetic_shaders: BTreeSet<Id>,
    root_xform: Option<[f32; 6]>,
    root_modulate: [f32; 4],
    default_filter: Option<Filter>,
    default_repeat: Option<Repeat>,
    next_handle: [u32; 6],
    next_serial: u64,
    // naming, as of the last apply
    named: HashMap<Id, Named>,
    tex_count: HashMap<Id, i64>,
    mesh_count: HashMap<Id, i64>,
    mat_count: HashMap<Id, i64>,
    mat_items: HashMap<Id, BTreeSet<Id>>,
    /// PM2: how many items name each multimesh, and which; and the meshes named only through a
    /// named multimesh as of the last apply (they are resident like an `add_mesh`'s).
    mm_count: HashMap<Id, i64>,
    mm_items: HashMap<Id, BTreeSet<Id>>,
    mm_meshes: BTreeSet<Id>,
    /// PM6a: how many items name each emitter, and which.
    pt_count: HashMap<Id, i64>,
    pt_items: HashMap<Id, BTreeSet<Id>>,
    rid_param_items: BTreeSet<Id>,
    mattex: BTreeSet<Id>,
    /// P3-CT: the texture ids whose entry was a canvas texture as of the last apply.
    canvas_ids: BTreeSet<Id>,
    /// CanvasTexture -> the channel image its draws wait for (`awaited_image`), as of the last
    /// apply. Its own RID stays valid throughout, so a change here is what replays the items
    /// naming it.
    awaited_channels: BTreeMap<Id, Id>,
    /// Images whose upload Godot refused with nothing resident before it: loading, like an awaited
    /// one, until the fallback uploads.
    failed_uploads: BTreeSet<Id>,
    /// Draw a state whose images or meshes are still missing, without what needs them. Off, a
    /// payload that was not provided fails the apply.
    pub(crate) omit_missing: bool,
    /// The payloads the receiver does not have (`mark_missing`), until one is provided or the
    /// state names it no longer.
    pub(crate) missing: BTreeSet<Hash>,
    /// The `ok` meshes with a RID, as of the last apply. What names a mesh replays when it enters
    /// or leaves this set, because no item changes with it.
    drawable_meshes: BTreeSet<Id>,
    /// Textures made ahead of the next apply (`upload`): payload -> the executor's slot.
    pub(crate) uploaded: HashMap<Hash, u32>,
    /// Resident image -> live CanvasTextures currently binding it, on any channel.
    canvas_channel_users: BTreeMap<Id, BTreeSet<Id>>,
    /// G8kf (render-stream.md "Textures and variants"): texture id -> the items whose last replay
    /// skipped a command naming it as undrawable. When an apply uploads that texture (a
    /// `delivery-pending` entry returning as `ok`), those items replay their content, since no
    /// item entry changed to make a delta apply visit them.
    skipped_items: BTreeMap<Id, BTreeSet<Id>>,
    /// The undrawable texture ids texture_for() met since the last take (replay is `&self`).
    tex_skips: std::cell::RefCell<Vec<Id>>,
    /// MRA: the material walk's own bookkeeping (`apply_materials` visits only what can send a
    /// call unless `full_scan`).
    mat_walk: MatWalk,
    /// `canvas2d`: the global shader parameters and the shaders that read them.
    globals: globals::Globals,
}

/// MRA: what `apply_materials` needs to visit only the materials that can send a call. A
/// resident, named material sends nothing unless it is newly named, its entry changed, its
/// shader's entry changed or its shader RID moved, a texture its `rid` parameters name changed
/// RID, or it is visited every transaction anyway (a shader reading TIME, or a parameter named
/// twice, whose full walk sets it each time).
#[derive(Default)]
struct MatWalk {
    /// The named materials of the last apply.
    prev_named: BTreeSet<Id>,
    /// Materials to visit at every apply.
    always: BTreeSet<Id>,
    /// Materials with `rid` parameters -> the texture ids they name.
    rid_texs: BTreeMap<Id, Vec<Id>>,
    /// The planner flags a parameter's sent value depends on, as of the last apply.
    flags: Option<(bool, bool, Sabotage)>,
}

fn bump(map: &mut HashMap<Id, i64>, id: Id, by: i64) {
    *map.entry(id).or_insert(0) += by;
}

fn count(map: &HashMap<Id, i64>, id: Id) -> i64 {
    map.get(&id).copied().unwrap_or(0)
}

impl Planner {
    pub fn new() -> Planner {
        Planner {
            root_modulate: WHITE,
            ..Planner::default()
        }
    }

    // Restore the exact host state for removed overrides and emit only retained item ops.
    // No payload work, statistics, sequence advancement or new transaction is involved.
    pub(crate) fn redraw_movement(
        &mut self, movement: &render_stream_core::apply::movement::Movement, ops: &mut OpBuf,
    ) {
        self.redraw_movement_rows(movement.native(), ops);
    }

    fn redraw_movement_rows(
        &mut self,
        rows: impl Iterator<Item = (Id, [f32; 6], Option<i64>, bool)>,
        ops: &mut OpBuf,
    ) {
        let mut previous = std::mem::take(&mut self.movement_items);
        let emit = |ops: &mut OpBuf, item: &ItemM, xf: &[f32; 6], z: Option<i64>, restore: bool, visible: bool| {
            let rid = RidRef::Item(item.handle);
            ops.op(Op::ItemSetTransform, 1);
            ops.rid(rid);
            ops.fs(xf);
            // A normal pose update must not replace the inherited host z. Restore
            // the latest host values once when a previously raised item is lowered.
            if z.is_some() || restore {
                ops.op(Op::ItemSetZRelative, 1);
                ops.rid(rid);
                ops.b(z.is_none() && item.z_relative);
                ops.op(Op::ItemSetZIndex, 1);
                ops.rid(rid);
                ops.i64(z.unwrap_or(item.z_index));
            }
            ops.op(Op::ItemSetVisible, 1);
            ops.rid(rid);
            ops.b(item.visible && visible);
        };
        for (id, xf, z, visible) in rows {
            if let Some(item) = self.items.get(&id) {
                emit(ops, item, &xf, z, previous.remove(&id).unwrap_or(false), visible);
                self.movement_items.insert(id, z.is_some());
            }
        }
        for (id, raised) in previous {
            if let Some(item) = self.items.get(&id) {
                emit(ops, item, &item.xform, None, raised, true);
            }
        }
        if self.background.is_some() {
            self.release_moving_background(ops);
        }
    }

    pub fn configure_hsr(&mut self, name: &str) -> bool {
        match name {
            "skip-covered-readers" => {
                if self.skip_readers.is_none() { self.skip_readers = Some(Box::default()); }
            }
            "" | "off" => {
                if let Some(skip) = self.skip_readers.take() { self.touched.items.extend(skip.hidden.keys()); }
            }
            _ => return false,
        }
        true
    }

    fn handle(&mut self, kind: usize) -> u32 {
        let h = self.next_handle[kind];
        self.next_handle[kind] += 1;
        h
    }

    fn serial(&mut self) -> u64 {
        self.next_serial += 1;
        self.next_serial
    }

    /// `begin_session()`: clear colour, canvas 1 (the viewport's own canvas), its transform and the
    /// cull mask.
    pub fn begin_session(
        &mut self,
        ops: &mut OpBuf,
        clear: [f32; 4],
        root_xform: [f32; 6],
        cull_mask: i64,
    ) {
        let ops_before = ops.rs_calls;
        ops.op(Op::SetDefaultClearColor, 1);
        ops.fs(&clear);
        self.canvases.insert(
            1,
            CanvasM {
                rid: RidRef::RootCanvas,
                owned: false,
                children: Vec::new(),
                attached: false,
                layer: 0,
                sublayer: 0,
                xform: IDENTITY,
                modulate: WHITE,
            },
        );
        self.root_xform = Some(root_xform);
        ops.op(Op::ViewportSetCanvasTransform, 1);
        ops.rid(RidRef::RootCanvas);
        ops.fs(&root_xform);
        ops.op(Op::ViewportSetCanvasCullMask, 1);
        ops.i64(cull_mask);
        self.rs_calls += (ops.rs_calls - ops_before) as i64;
        self.touched.clear();
    }

    pub fn root_canvas_xform(&self) -> Vec<f32> {
        self.root_xform.map(|x| x.to_vec()).unwrap_or_default()
    }
    pub fn owned_rids(&self) -> i64 {
        self.background.as_ref().map_or(0, |bg| bg.owned_rids()) + (self.items.len()
            + self.textures.len()
            + self.meshes.len()
            + self.shaders.len()
            + self.process_variants.len()
            + self.materials.len()
            + self.multimeshes.len()
            + self.particles.len()
            + self.canvases.values().filter(|c| c.owned).count()) as i64
    }
    pub fn resident(&self) -> [i64; 5] {
        [
            self.items.len() as i64,
            self.textures.len() as i64,
            self.meshes.len() as i64,
            (self.shaders.len() + self.process_variants.len()) as i64,
            self.materials.len() as i64,
        ]
    }

    /// W11d (render-stream.md "Resource record"): the payload hashes the display draws from
    /// (names(S_d) as this receiver holds it): each resident texture's uploaded hash, each mesh's
    /// hashed surfaces, each shader's code hash and `drawn_world`. `Retention::sweep_with` keeps
    /// these.
    pub fn displayed_hashes(&self) -> std::collections::HashSet<Hash> {
        let mut out = std::collections::HashSet::new();
        out.extend(self.textures.values().filter_map(|t| t.hash));
        for m in self.meshes.values() {
            out.extend(m.hashes.iter().copied());
        }
        out.extend(self.shaders.values().filter_map(|s| s.hash));
        out.extend(self.drawn_world.iter().copied());
        out
    }

    // ------------------------------------------------------------------------- naming

    fn sync(&self, st: &ResolvedState) -> Sync {
        let mut s = Sync::default();
        let ids: Vec<Id> = if self.full_scan {
            self.named
                .keys()
                .copied()
                .chain(st.items.keys().copied())
                .collect::<BTreeSet<_>>()
                .into_iter()
                .collect()
        } else {
            self.touched.items.iter().copied().collect()
        };
        for id in ids {
            let new = st.items.get(&id).map(named_of);
            let old = self.named.get(&id);
            if old == new.as_ref() {
                continue;
            }
            if let Some(o) = old {
                for &t in &o.textures {
                    bump(&mut s.tex, t, -1);
                }
                for &m in &o.meshes {
                    bump(&mut s.mesh, m, -1);
                }
                if let Some(m) = o.material {
                    bump(&mut s.mat, m, -1);
                }
                for &m in &o.multimeshes {
                    bump(&mut s.mm, m, -1);
                }
                for &p in &o.particles {
                    bump(&mut s.pt, p, -1);
                }
            }
            if let Some(n) = &new {
                for &t in &n.textures {
                    bump(&mut s.tex, t, 1);
                }
                for &m in &n.meshes {
                    bump(&mut s.mesh, m, 1);
                }
                if let Some(m) = n.material {
                    bump(&mut s.mat, m, 1);
                }
                for &m in &n.multimeshes {
                    bump(&mut s.mm, m, 1);
                }
                for &p in &n.particles {
                    bump(&mut s.pt, p, 1);
                }
            }
            s.items.push((id, new));
        }
        s
    }

    /// `_named_material_ids()`: the `ok` materials some item names as its own material.
    fn named_materials(&self, st: &ResolvedState, s: &Sync) -> BTreeSet<Id> {
        let mut out = BTreeSet::new();
        for id in self.mat_count.keys().chain(s.mat.keys()) {
            if count(&self.mat_count, *id) + count(&s.mat, *id) > 0
                && st
                    .materials
                    .get(id)
                    .is_some_and(|m| m.status == EntryStatus::Ok)
            {
                out.insert(*id);
            }
        }
        // PM6a: the process materials of the resident emitters (no item names them).
        for p in self.pt_now(st, s) {
            if let Some(m) = st.particles[&p].process_material {
                if st
                    .materials
                    .get(&m)
                    .is_some_and(|e| e.status == EntryStatus::Ok)
                {
                    out.insert(m);
                }
            }
        }
        out
    }

    /// PM6a: the emitters an apply of `st` makes resident: every `ok` entry an item's
    /// `add_particles` names, and (transitively) the `ok` subemitters they name.
    fn pt_now(&self, st: &ResolvedState, s: &Sync) -> BTreeSet<Id> {
        let mut out = BTreeSet::new();
        if self.sab.undrawn_particles || (self.pt_count.is_empty() && s.pt.is_empty()) {
            return out;
        }
        let ok = |id: &Id| {
            st.particles
                .get(id)
                .is_some_and(|e| e.status == EntryStatus::Ok)
        };
        let mut stack: Vec<Id> = Vec::new();
        for id in self.pt_count.keys().chain(s.pt.keys()) {
            if count(&self.pt_count, *id) + count(&s.pt, *id) > 0 && ok(id) {
                stack.push(*id);
            }
        }
        while let Some(id) = stack.pop() {
            if out.insert(id) {
                if let Some(sub) = st.particles[&id].subemitter {
                    if ok(&sub) && !out.contains(&sub) {
                        stack.push(sub);
                    }
                }
            }
        }
        out
    }

    /// `_named_shader_ids()`.
    fn named_shaders(st: &ResolvedState, mats: &BTreeSet<Id>) -> BTreeSet<Id> {
        let mut out = BTreeSet::new();
        for m in mats {
            if let Some(sid) = st.materials[m].shader {
                if st
                    .shaders
                    .get(&sid)
                    .is_some_and(|s| s.status == EntryStatus::Ok)
                {
                    out.insert(sid);
                }
            }
        }
        out
    }

    /// The textures the named materials' `rid` parameters and their shaders' default textures name.
    fn material_textures(
        st: &ResolvedState,
        mats: &BTreeSet<Id>,
        shaders: &BTreeSet<Id>,
    ) -> BTreeSet<Id> {
        let mut out = BTreeSet::new();
        for m in mats {
            for p in &st.materials[m].params {
                if p.ty == VariantType::Rid {
                    if let ParamValue::Tex(t) = p.value {
                        out.insert(t);
                    }
                }
            }
        }
        for s in shaders {
            for d in &st.shaders[s].default_textures {
                out.insert(d.tex);
            }
        }
        out
    }

    /// P3-CT: the channel textures (diffuse, normal and specular) of the named `ok` canvas
    /// textures (named by an item, or through `named_now`, the named materials' textures). A
    /// canvas texture draws them, so they are named through it although no command names them
    /// (render-stream.md "Textures and variants"). LAR8 retired GAP2-RX's adopted shortcut: an
    /// adopted canvas texture is named like any other.
    fn canvas_images(
        &self,
        st: &ResolvedState,
        s: &Sync,
        named_now: &BTreeSet<Id>,
    ) -> BTreeSet<Id> {
        let named =
            |x: Id| count(&self.tex_count, x) + count(&s.tex, x) > 0 || named_now.contains(&x);
        let mut out = BTreeSet::new();
        for &c in self.canvas_ids.iter().chain(self.touched.textures.iter()) {
            let Some(e) = st.textures.get(&c) else {
                continue;
            };
            if e.kind != TextureKind::Canvas || e.status != EntryStatus::Ok {
                continue;
            }
            if !named(c) {
                continue;
            }
            if let Some(ct) = &e.canvas {
                out.extend(canvas_channels(ct).into_iter().flatten());
            }
        }
        out
    }

    /// The textures an apply of `st` names besides the items' own commands: the named materials'
    /// (`material_textures`) and the named canvas textures' channels (`canvas_images`).
    fn indirect_textures(
        &self,
        st: &ResolvedState,
        s: &Sync,
        mats: &BTreeSet<Id>,
        shaders: &BTreeSet<Id>,
    ) -> BTreeSet<Id> {
        let mut out = Self::material_textures(st, mats, shaders);
        out.extend(self.globals.textures(st, shaders));
        let images = self.canvas_images(st, s, &out);
        out.extend(images);
        out
    }

    /// PM2: the meshes the named `ok` multimeshes draw (`multimesh_set_mesh`). Resident like a
    /// mesh an `add_mesh` names: no command names them, the multimesh does.
    fn mm_meshes_now(&self, st: &ResolvedState, s: &Sync) -> BTreeSet<Id> {
        let mut out = BTreeSet::new();
        // PM6a: the resident emitters' draw-pass meshes are named the same way.
        for p in self.pt_now(st, s) {
            for mesh in st.particles[&p].draw_passes.iter().flatten() {
                out.insert(*mesh);
            }
        }
        if self.mm_count.is_empty() && s.mm.is_empty() {
            return out;
        }
        for id in self.mm_count.keys().chain(s.mm.keys()) {
            if count(&self.mm_count, *id) + count(&s.mm, *id) <= 0 {
                continue;
            }
            if let Some(m) = st.multimeshes.get(id) {
                if m.status == EntryStatus::Ok {
                    if let Some(mesh) = m.mesh {
                        out.insert(mesh);
                    }
                }
            }
        }
        out
    }

    /// The named textures and meshes an apply must look at, ascending: every named one under
    /// full_scan (or a sabotage that keeps residency stale on purpose), else those newly named
    /// or whose entry a transaction touched.
    fn candidates(
        &self,
        st: &ResolvedState,
        s: &Sync,
        mattex_now: &BTreeSet<Id>,
        mm_meshes_now: &BTreeSet<Id>,
    ) -> (Vec<Id>, Vec<Id>) {
        let tex_now =
            |x: Id| count(&self.tex_count, x) + count(&s.tex, x) > 0 || mattex_now.contains(&x);
        let tex_last = |x: Id| count(&self.tex_count, x) > 0 || self.mattex.contains(&x);
        let all_tex = self.full_scan || self.sab.reupload || self.sab.stale_texture;
        let mut tex = BTreeSet::new();
        if all_tex {
            for &x in self
                .tex_count
                .keys()
                .chain(s.tex.keys())
                .chain(mattex_now.iter())
            {
                if tex_now(x) {
                    tex.insert(x);
                }
            }
        } else {
            for &x in self
                .touched
                .textures
                .iter()
                .chain(s.tex.keys())
                .chain(mattex_now.iter())
            {
                if tex_now(x) && (self.touched.textures.contains(&x) || !tex_last(x)) {
                    tex.insert(x);
                }
            }
        }
        let mesh_now = |x: Id| {
            count(&self.mesh_count, x) + count(&s.mesh, x) > 0 || mm_meshes_now.contains(&x)
        };
        let mesh_last = |x: Id| count(&self.mesh_count, x) > 0 || self.mm_meshes.contains(&x);
        let all_mesh = self.full_scan || self.sab.stale_mesh || self.sab.drop_mesh_surface;
        let mut mesh = BTreeSet::new();
        if all_mesh {
            for &x in self
                .mesh_count
                .keys()
                .chain(s.mesh.keys())
                .chain(mm_meshes_now.iter())
            {
                if mesh_now(x) {
                    mesh.insert(x);
                }
            }
        } else {
            for &x in self
                .touched
                .meshes
                .iter()
                .chain(s.mesh.keys())
                .chain(mm_meshes_now.iter())
            {
                if mesh_now(x) && (self.touched.meshes.contains(&x) || !mesh_last(x)) {
                    mesh.insert(x);
                }
            }
        }
        // What was left out is asked for, and drawn once it arrives, with no entry changed.
        if !self.missing.is_empty() {
            tex.extend(
                st.textures
                    .keys()
                    .filter(|&&x| tex_now(x) && self.image_missing(st, x)),
            );
            mesh.extend(
                st.meshes
                    .keys()
                    .filter(|&&x| mesh_now(x) && self.mesh_missing(st, x)),
            );
        }
        (tex.into_iter().collect(), mesh.into_iter().collect())
    }

    fn commit(&mut self, s: Sync, mattex_now: BTreeSet<Id>, mm_meshes_now: BTreeSet<Id>) {
        for (id, v) in &s.mm {
            bump(&mut self.mm_count, *id, *v);
            if self.mm_count[id] == 0 {
                self.mm_count.remove(id);
            }
        }
        self.mm_meshes = mm_meshes_now;
        for (id, v) in &s.pt {
            bump(&mut self.pt_count, *id, *v);
            if self.pt_count[id] == 0 {
                self.pt_count.remove(id);
            }
        }
        for (id, v) in s.tex {
            bump(&mut self.tex_count, id, v);
            if self.tex_count[&id] == 0 {
                self.tex_count.remove(&id);
            }
        }
        for (id, v) in s.mesh {
            bump(&mut self.mesh_count, id, v);
            if self.mesh_count[&id] == 0 {
                self.mesh_count.remove(&id);
            }
        }
        for (id, v) in s.mat {
            bump(&mut self.mat_count, id, v);
            if self.mat_count[&id] == 0 {
                self.mat_count.remove(&id);
            }
        }
        for (id, new) in s.items {
            if let Some(old) = self.named.get(&id) {
                for m in &old.multimeshes {
                    if let Some(set) = self.mm_items.get_mut(m) {
                        set.remove(&id);
                        if set.is_empty() {
                            self.mm_items.remove(m);
                        }
                    }
                }
                for p in &old.particles {
                    if let Some(set) = self.pt_items.get_mut(p) {
                        set.remove(&id);
                        if set.is_empty() {
                            self.pt_items.remove(p);
                        }
                    }
                }
                if let Some(m) = old.material {
                    if let Some(set) = self.mat_items.get_mut(&m) {
                        set.remove(&id);
                        if set.is_empty() {
                            self.mat_items.remove(&m);
                        }
                    }
                }
            }
            self.rid_param_items.remove(&id);
            match new {
                Some(n) => {
                    if let Some(m) = n.material {
                        self.mat_items.entry(m).or_default().insert(id);
                    }
                    for &m in &n.multimeshes {
                        self.mm_items.entry(m).or_default().insert(id);
                    }
                    for &p in &n.particles {
                        self.pt_items.entry(p).or_default().insert(id);
                    }
                    if n.rid_params {
                        self.rid_param_items.insert(id);
                    }
                    self.named.insert(id, n);
                }
                None => {
                    self.named.remove(&id);
                }
            }
        }
        self.mattex = mattex_now;
    }

    // ------------------------------------------------------------------------- needed

    /// `needed()`: the payloads an apply of `st` reads that are not resident with that content.
    pub fn needed(&self, st: &ResolvedState) -> Needed {
        let s = self.sync(st);
        let mats = self.named_materials(st, &s);
        let shaders = Self::named_shaders(st, &mats);
        let mattex_now = self.indirect_textures(st, &s, &mats, &shaders);
        let mm_meshes_now = self.mm_meshes_now(st, &s);
        let (tex, mesh) = self.candidates(st, &s, &mattex_now, &mm_meshes_now);
        let mut out = Needed::default();
        let mut seen: BTreeSet<Hash> = BTreeSet::new();
        let mut variants: BTreeSet<Hash> = BTreeSet::new();
        for sid in &shaders {
            let e = &st.shaders[sid];
            let current = self.shaders.get(sid).is_some_and(|m| m.hash == e.hash);
            if e.source == Some(ShaderSource::Withheld) && !current {
                out.library
                    .push(e.hash.map(|h| h.to_hex()).unwrap_or_default());
            }
            if e.source != Some(ShaderSource::Payload) {
                continue;
            }
            let Some(h) = e.hash else { continue };
            if current {
                continue;
            }
            if seen.insert(h) {
                out.hashes.push(h);
                out.shader_hashes.push(h);
            }
        }
        for mid in &mesh {
            let Some(e) = st.meshes.get(mid) else {
                continue;
            };
            if e.status != EntryStatus::Ok {
                continue;
            }
            for (k, surf) in e.surfaces.iter().enumerate() {
                // /11: a dynamic surface has no payload (its body is in `mesh_u8`).
                let Some(h) = surf.hash else { continue };
                if self
                    .meshes
                    .get(mid)
                    .is_some_and(|m| m.hashes.get(k) == Some(&h))
                {
                    continue;
                }
                if seen.insert(h) {
                    out.hashes.push(h);
                    out.mesh_hashes.push(h);
                }
            }
        }
        for tid in &tex {
            let Some(e) = st.textures.get(tid) else {
                continue;
            };
            if e.kind != TextureKind::Image || e.status != EntryStatus::Ok {
                continue;
            }
            let Some(sel) = self.delivery.select(e) else {
                continue;
            };
            let h = sel.hash;
            let same = self.textures.get(tid).is_some_and(|t| t.holds(&self.delivery, e, h));
            if same && !self.sab.reupload {
                continue;
            }
            out.texture_ids.push(*tid);
            if seen.insert(h) {
                out.hashes.push(h);
                if sel.encoding == "uastc" {
                    out.ktx2_hashes.push(h);
                }
            }
            // Apart from the fetch list: a use under another encoding may have named it first.
            if self.delivery.checks_body(sel.encoding) && variants.insert(h) {
                out.variant_hashes.push(h);
            }
        }
        out
    }

    /// Of `needed`, the payloads that become textures nothing holds yet, which `upload` can make
    /// ahead of the apply. An update or a replacement changes a texture that is being drawn, and
    /// a KTX2 file is transcoded by the engine against its entry: both wait for the apply.
    pub fn uploadable(&self, st: &ResolvedState, needed: &Needed) -> Vec<Hash> {
        if self.sab.short_astc_image {
            return Vec::new();
        }
        let mut out = Vec::new();
        for id in &needed.texture_ids {
            if self.textures.contains_key(id) {
                continue;
            }
            let Some(sel) = st.textures.get(id).and_then(|e| self.delivery.select(e)) else {
                continue;
            };
            if sel.encoding != "uastc" && !out.contains(&sel.hash) {
                out.push(sel.hash);
            }
        }
        out
    }

    /// The image of one payload as a texture in a slot of its own, exactly as the apply's own
    /// create would send it.
    pub fn upload(&mut self, hash: Hash, payload: &[u8], ops: &mut OpBuf) -> bool {
        if self.uploaded.contains_key(&hash) {
            return false;
        }
        let Ok(image) = payload::decode_texture(payload) else {
            return false;
        };
        let mut reduced = Vec::new();
        let p = image::fit(image, self.delivery.limit(), &mut reduced);
        let slot = self.uploaded.len() as u32;
        // Counted when an apply adopts it, so an apply reports the same calls either way.
        ops.op(Op::Texture2dUpload, 0);
        ops.u(slot);
        image_operands(ops, &p, 0);
        self.uploaded.insert(hash, slot);
        true
    }
}

#[cfg(test)]
mod tests;

#[cfg(test)]
mod static_particles_tests;

#[cfg(test)]
#[path = "plan/root_view_tests.rs"]
mod root_view_tests;

#[cfg(test)]
#[path = "plan/canvas_map_tests.rs"]
mod canvas_map_tests;

#[cfg(test)]
#[path = "plan_psv_tests.rs"]
mod psv_tests;

#[cfg(test)]
// The shared fixture file (included by plan_skip_tests.rs) is used in part and owned by rs-core.
#[allow(dead_code, unused_imports, clippy::unnecessary_cast)]
#[path = "plan_skip_tests.rs"]
mod skip_tests;

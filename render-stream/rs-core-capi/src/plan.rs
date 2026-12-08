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
    fold_process_switches_from_decls, process_switch_decls, process_switch_values_from_decls,
    process_switch_values_match, ProcessSwitchDecl, ProcessSwitchValues,
};
use render_stream_core::delivery::DeliveryPrefs;
use render_stream_core::payload::{self, MeshPayload, TexturePayload};
use render_stream_core::state::*;
use std::collections::{BTreeMap, BTreeSet, HashMap};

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
    /// CG1 (render-stream-10.md "Receivers"): never issue `canvas_item_set_canvas_group_mode`, so
    /// a group owner draws as a plain item (its children unclipped, nothing composited).
    pub drop_canvas_group: bool,
    /// CG1: issue every wire `copy_to_backbuffer` with `Rect2()` (the rect dropped), so the
    /// engine copies the whole target instead of the region.
    pub full_backbuffer_copy: bool,
    /// P3-TM: the host's shader time is ignored: every `TIME` reads 0.
    pub shader_time_frozen: bool,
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
            "undrawn-multimesh" => s.undrawn_multimesh = true,
            "ignore-identity-transform" => s.ignore_identity_transform = true,
            "undrawn-particles" => s.undrawn_particles = true,
            "undrawn-particle-items" => s.undrawn_particle_items = true,
            "ignore-particle-emits" => s.ignore_particle_emits = true,
            "drop-particles-restart" => s.drop_particles_restart = true,
            "gl-particle-colors" => s.gl_particle_colors = true,
            "no-subparticle-stub" => s.no_subparticle_stub = true,
            "no-process-variants" => s.no_process_variants = true,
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
    /// W11d (render-stream-11.md "Receivers"): the newest body of every /11 dynamic mesh surface
    /// (`Core`'s, ingested at accept); empty below /11.
    pub dynamic: &'a DynamicMeshes,
    /// PM2: the newest buffer of every `ok` /11 multimesh (`Core`'s, ingested at accept).
    pub multimeshes: &'a MmStore,
    /// PM6a: the `particle_emits` of every transaction accepted since the last apply, in accept
    /// and list order (`Core`'s, copied at accept); empty below /12.
    pub particle_emits: &'a [ParticleEmit],
    /// The stream's wire version: from /8 a texture payload may be a float format (D9).
    pub version: u8,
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
        payload::decode_texture_v(bytes, self.version)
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
    /// P3-CT: the serial of the diffuse texture RID the last `canvas_texture_set_channel` bound
    /// (0: none, or `RID()`).
    canvas_diffuse_serial: u64,
    /// The image id actually bound to this CanvasTexture, mirrored in `canvas_channel_users`.
    canvas_diffuse: Option<Id>,
    /// G8ku (D6 `keep`): the entry version the resident image was uploaded for.
    version: i64,
    /// The size the Godot texture draws at: its image's after a create or replace (Godot starts
    /// a new texture without an override, and `texture_replace` takes the replacement's), kept by
    /// an update, and the last `texture_set_size_override` (render-stream-15.md "Size override").
    logical: [i64; 2],
}

/// Brings a resident image's Godot size to the entry's logical size. Godot cannot clear an
/// override, so a removed one is set back to the payload's size, which is what `want` then is.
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

/// PM2: one resident multimesh as last sent to the RenderingServer (GLES3's model of it, as
/// render-stream-11.md "As built (PM1)" rule 13 describes the host's).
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
    /// "<name>/<index>" -> (name, index, texture serial), in insertion order.
    defaults: Vec<(String, Box<str>, i64, u64)>,
    /// Rewritten process code, retained only for GLES3 shaders with foldable switches.
    process_code: Option<String>,
    /// Owned declarations whose source ranges address the retained rewritten process code.
    process_switches: Vec<ProcessSwitchDecl>,
}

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

fn named_of(item: &Item, version: u8) -> Named {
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
    if version >= 5 {
        for p in &item.instance_params {
            if p.ty == VariantType::Rid {
                if let ParamValue::Tex(t) = p.value {
                    n.textures.push(t);
                    n.rid_params = true;
                }
            }
        }
        n.material = item.material;
    }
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
    /// /12 (PM5, render-stream-12.md "Receivers"): `add_particles` commands left undrawn (typed
    /// `particles-undrawn`) until PM6 replays the emitters; a stats key only when non-zero.
    particles_commands_undrawn: i64,
    /// PM2 (render-stream-11.md "As built (PM2)"): `multimesh_resources`, written only when one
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
    /// PM6a (render-stream-12.md "As built (PM6a)"): `particles_resources`, written only when one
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

// ----------------------------------------------------------------------------------- planner

#[derive(Default)]
pub struct Planner {
    pub sab: Sabotage,
    pub skip_readers: Option<Box<crate::skip_readers::SkipReaders>>,
    pub skip_viewport: [i32; 4],
    pub skip_cull_mask: u32,
    pub ablation: Option<crate::ablation::NativeAblation>,
    pub ablation_error: Option<String>,
    pub policy: render_stream_core::apply::RenderPolicy,
    pub pinned_shader_time: Option<f64>,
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
    /// PFB (render-stream-12.md "As built (PFB)"): the receiver renders with gl_compatibility
    /// (the adapter sets it from `RenderingServer.get_current_rendering_method()`), which uploads
    /// a particles material's colour uniforms as given.
    pub gl_compatibility: bool,
    /// PFB: the session's host linearizes a particles material's colour uniforms
    /// (`render_stream_core::apply::particles::host_linearizes_particle_colors` of its
    /// `engine.rendering_method`). With [`Planner::gl_compatibility`], the planner sets a
    /// `particles` shader's material `color` parameters as the host's shader read them.
    pub host_linear_colors: bool,
    version: u8,
    canvases: BTreeMap<Id, CanvasM>,
    items: BTreeMap<Id, ItemM>,
    textures: BTreeMap<Id, TexM>,
    meshes: BTreeMap<Id, MeshM>,
    shaders: BTreeMap<Id, ShaderM>,
    materials: BTreeMap<Id, MaterialM>,
    process_variants: BTreeMap<ProcessVariantKey, ProcessVariantM>,
    /// PM2: the resident multimeshes (named `ok` /11 entries).
    multimeshes: BTreeMap<Id, MultimeshM>,
    /// PM6a: the resident emitters (named `ok` /12 entries and their `ok` subemitters).
    particles: BTreeMap<Id, ParticlesM>,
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
    /// Resident image -> live CanvasTextures currently binding it (diffuse is the supported channel).
    canvas_channel_users: BTreeMap<Id, BTreeSet<Id>>,
    /// G8kf (render-stream-9.md "Texture reasons"): texture id -> the items whose last replay
    /// skipped a command naming it as undrawable. When an apply uploads that texture (a
    /// `delivery-pending` entry returning as `ok`), those items replay their content, since no
    /// item entry changed to make a delta apply visit them.
    skipped_items: BTreeMap<Id, BTreeSet<Id>>,
    /// The undrawable texture ids texture_for() met since the last take (replay is `&self`).
    tex_skips: std::cell::RefCell<Vec<Id>>,
    /// MRA: the material walk's own bookkeeping (`apply_materials` visits only what can send a
    /// call unless `full_scan`).
    mat_walk: MatWalk,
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
    /// cull mask. `version` is the stream's (it selects the /5 and /6 fields).
    pub fn begin_session(
        &mut self,
        ops: &mut OpBuf,
        version: u8,
        clear: [f32; 4],
        root_xform: [f32; 6],
        cull_mask: i64,
    ) {
        self.version = version;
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
        (self.items.len()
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

    /// W11d (render-stream-11.md "Receiver retention"): the payload hashes the display draws from
    /// (names(S_d) as this receiver holds it): each resident texture's uploaded hash, each mesh's
    /// hashed surfaces and each shader's code hash. `Retention::sweep_with` keeps these.
    pub fn displayed_hashes(&self) -> std::collections::HashSet<Hash> {
        let mut out = std::collections::HashSet::new();
        out.extend(self.textures.values().filter_map(|t| t.hash));
        for m in self.meshes.values() {
            out.extend(m.hashes.iter().copied());
        }
        out.extend(self.shaders.values().filter_map(|s| s.hash));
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
            let new = st.items.get(&id).map(|i| named_of(i, self.version));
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

    /// P3-CT: the diffuses of the named `ok` canvas textures (named by an item, or through
    /// `named_now`, the named materials' textures). A canvas texture draws its diffuse, so the
    /// diffuse is named through it although no command names it (render-stream-2.md "Texture").
    /// LAR8 retired GAP2-RX's adopted shortcut: an adopted canvas texture is named like any other.
    fn canvas_diffuses(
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
            if let Some(d) = e.canvas.as_ref().and_then(|ct| ct.diffuse) {
                out.insert(d);
            }
        }
        out
    }

    /// The textures an apply of `st` names besides the items' own commands: the named materials'
    /// (`material_textures`) and the named canvas textures' diffuses (`canvas_diffuses`).
    fn indirect_textures(
        &self,
        st: &ResolvedState,
        s: &Sync,
        mats: &BTreeSet<Id>,
        shaders: &BTreeSet<Id>,
    ) -> BTreeSet<Id> {
        let mut out = Self::material_textures(st, mats, shaders);
        let diffuses = self.canvas_diffuses(st, s, &out);
        out.extend(diffuses);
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
        let _ = st;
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
            let same = self.textures.get(tid).is_some_and(|t| {
                t.kind == TexKind::Image
                    && (t.hash == Some(h)
                        || t.hash.is_some_and(|r| self.delivery.keeps(e, r, t.version)))
            });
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
        }
        out
    }

    // ------------------------------------------------------------------------- apply

    fn prepare<'a>(
        &self,
        st: &ResolvedState,
        payloads: &'a Payloads,
        textures: &[Id],
        meshes: &[Id],
        shaders: &BTreeSet<Id>,
    ) -> Result<Prepared<'a>, String> {
        let mut out = Prepared::default();
        for id in textures {
            let Some(e) = st.textures.get(id) else {
                continue;
            };
            if e.status != EntryStatus::Ok || e.kind != TextureKind::Image {
                continue;
            }
            let Some(chosen) = self.delivery.select(e) else {
                continue;
            };
            let resident = self.textures.get(id);
            let kept = resident.is_some_and(|t| {
                t.kind == TexKind::Image
                    && (t.hash == Some(chosen.hash)
                        || t.hash.is_some_and(|r| self.delivery.keeps(e, r, t.version)))
            }) && !self.sab.reupload;
            let stale = self.sab.stale_texture
                && resident.is_some_and(|t| t.kind == TexKind::Image && &*t.format == "RGBA8");
            if kept || stale {
                continue;
            }
            let decoded = if chosen.encoding == "uastc" {
                payloads.ktx2(&chosen.hash, e)?
            } else {
                payloads.texture(&chosen.hash)?
            };
            out.textures.insert(*id, decoded);
        }
        for id in meshes {
            let Some(e) = st.meshes.get(id) else {
                continue;
            };
            if e.status != EntryStatus::Ok || e.is_dynamic() {
                continue;
            }
            for (k, h) in e.surfaces.iter().filter_map(|s| s.hash).enumerate() {
                let kept = self
                    .meshes
                    .get(id)
                    .filter(|m| m.hashes.get(k) == Some(&h))
                    .is_some_and(|m| m.surfaces.get(k).is_some());
                if !kept {
                    out.meshes.insert((*id, k), payloads.mesh(&h)?);
                }
            }
        }
        for id in shaders {
            let e = &st.shaders[id];
            let current = self.shaders.get(id).is_some_and(|s| s.hash == e.hash);
            if !current && e.source == Some(ShaderSource::Payload) {
                let h = e
                    .hash
                    .ok_or_else(|| format!("resource-invalid: shader {id} names no payload"))?;
                out.shaders.insert(*id, payloads.shader(&h)?);
            }
        }
        Ok(out)
    }

    fn texture_rid(&self, st: &ResolvedState, id: Id) -> (RidRef, u64) {
        match (st.textures.get(&id), self.textures.get(&id)) {
            (Some(e), Some(t)) if e.status == EntryStatus::Ok => {
                (RidRef::Texture(t.handle), t.serial)
            }
            _ => (RidRef::None, 0),
        }
    }

    /// `_texture_for()`: (drawable, RID, reason when not drawable).
    fn texture_for(&self, st: &ResolvedState, tex: Option<Id>) -> (bool, RidRef, &'static str) {
        let answer = self.texture_for_inner(st, tex);
        if !answer.0 {
            if let Some(id) = tex {
                self.tex_skips.borrow_mut().push(id);
            }
        }
        answer
    }

    fn texture_for_inner(&self, st: &ResolvedState, tex: Option<Id>) -> (bool, RidRef, &'static str) {
        let Some(id) = tex else {
            return (true, RidRef::None, "");
        };
        let Some(e) = st.textures.get(&id) else {
            return (false, RidRef::None, "unsupported-texture");
        };
        if e.status == EntryStatus::Freed {
            return (true, RidRef::None, "");
        }
        let Some(t) = self.textures.get(&id) else {
            return (false, RidRef::None, "unsupported-texture");
        };
        if e.status != EntryStatus::Ok {
            return (false, RidRef::None, "unsupported-texture");
        }
        if self.sab.refuse_canvas_texture && e.kind == TextureKind::Canvas {
            return (false, RidRef::None, "canvas-texture-headless");
        }
        (true, RidRef::Texture(t.handle), "")
    }

    fn container_rid(&self, c: Option<Container>) -> RidRef {
        match c {
            None => RidRef::None,
            Some(Container::Canvas(id)) => self.canvases[&id].rid,
            Some(Container::Item(id)) => RidRef::Item(self.items[&id].handle),
        }
    }

    fn children_of(&mut self, c: Container) -> Option<&mut Vec<Id>> {
        match c {
            Container::Canvas(id) => self.canvases.get_mut(&id).map(|c| &mut c.children),
            Container::Item(id) => self.items.get_mut(&id).map(|i| &mut i.children),
        }
    }

    /// Compare a borrowed parameter without serializing its Variant or allocating a key.
    fn param_matches(&self, st: &ResolvedState, p: &Param, key: &ParamKey) -> bool {
        if p.ty == VariantType::Rid {
            let serial = match &p.value {
                ParamValue::Tex(t) => self.texture_rid(st, *t).1,
                _ => 0,
            };
            return *key == ParamKey::Rid(serial);
        }
        let ParamKey::Val(ty, bits) = key else {
            return false;
        };
        if *ty != p.ty {
            return false;
        }
        match (bits, &p.value) {
            (ParamBits::Nil, ParamValue::Nil) => true,
            (ParamBits::Tex(a), ParamValue::Tex(b)) => a == b,
            (ParamBits::Nums(xs, 0), ParamValue::Scalar(x)) => xs.as_slice() == [x.to_bits()],
            (ParamBits::Nums(xs, kind), ParamValue::Flat(ys)) if *kind == 1 => {
                xs.len() == ys.len() && xs.iter().zip(ys).all(|(x, y)| *x == y.to_bits())
            }
            (ParamBits::Nums(xs, kind), ParamValue::Nested { components, values })
                if *kind == 2 + components =>
            {
                xs.len() == values.len() && xs.iter().zip(values).all(|(x, y)| *x == y.to_bits())
            }
            _ => false,
        }
    }

    /// The parameter's Variant (vt) and its comparison key (`_param_variant`, `_param_key`).
    fn param(&self, st: &ResolvedState, p: &Param) -> (Vt, ParamKey) {
        let mut v = Vt::new();
        let key = if p.ty == VariantType::Rid {
            let (rid, serial) = match &p.value {
                ParamValue::Tex(t) => self.texture_rid(st, *t),
                _ => (RidRef::None, 0),
            };
            if matches!(p.value, ParamValue::Nil) {
                v.nil();
            } else {
                v.rid(rid);
            }
            ParamKey::Rid(serial)
        } else {
            write_param_variant(&mut v, p);
            ParamKey::Val(p.ty, param_bits(&p.value))
        };
        (v, key)
    }

    /// `apply_state()`: reconciles the RenderingServer with `st`, writing the calls to `ops` and
    /// the statistics Dictionary to `stats`. Every payload needed() named must be in `payloads`.
    pub fn apply(
        &mut self,
        st: &ResolvedState,
        payloads: &Payloads,
        ops: &mut OpBuf,
        stats: &mut Vt,
    ) -> Result<(), String> {
        if let Some(error) = &self.ablation_error {
            return Err(error.clone());
        }
        let Some(mut ablation) = self.ablation.take() else {
            return self.apply_inner(st, payloads, ops, stats);
        };
        let delta = TxDelta {
            full: self.full_scan,
            canvases_upserted: self.touched.canvases.iter().copied().collect(),
            textures_upserted: self.touched.textures.iter().copied().collect(),
            meshes_upserted: self.touched.meshes.iter().copied().collect(),
            shaders_upserted: self.touched.shaders.iter().copied().collect(),
            materials_upserted: self.touched.materials.iter().copied().collect(),
            multimeshes_upserted: self.touched.multimeshes.iter().copied().collect(),
            particles_upserted: self.touched.particles.iter().copied().collect(),
            items_upserted: self.touched.items.iter().copied()
                .filter(|id| st.items.contains_key(id)).collect(),
            items_removed: self.touched.items.iter().copied()
                .filter(|id| !st.items.contains_key(id)).collect(),
            ..TxDelta::default()
        };
        let result = match ablation.project(st, payloads, &delta) {
            Ok((projected, changed)) => {
                self.touched.items.extend(changed);
                self.apply_inner(projected, payloads, ops, stats)
            }
            Err(error) => Err(error),
        };
        if result.is_ok() {
            let n = u32::from_le_bytes(stats.out[1..5].try_into().unwrap());
            stats.out[1..5].copy_from_slice(&(n + 1).to_le_bytes());
            stats.key("ablation_json");
            stats.str(&ablation.selector.json());
        }
        self.ablation = Some(ablation);
        result
    }

    fn apply_inner(
        &mut self,
        st: &ResolvedState,
        payloads: &Payloads,
        ops: &mut OpBuf,
        stats: &mut Vt,
    ) -> Result<(), String> {
        let ops_before = ops.rs_calls;
        let mut c = Counters::default();
        let mut uploads: Vec<Upload> = Vec::new();
        let mut mesh_uploads = MeshUploadRows::new(self.summary_uploads);
        let mut unsupported: Vec<UnsupportedCommand> = Vec::new();
        let mut skipped_shaders: Vec<SkippedShader> = Vec::new();
        let v5 = self.version >= 5;

        let s = self.sync(st);
        let mats_now = self.named_materials(st, &s);
        let shaders_now = Self::named_shaders(st, &mats_now);
        let mattex_now = self.indirect_textures(st, &s, &mats_now, &shaders_now);
        let mm_meshes_now = self.mm_meshes_now(st, &s);
        let (tex_cands, mesh_cands) = self.candidates(st, &s, &mattex_now, &mm_meshes_now);
        // A failed plan is never executed. Leave both RID ownership and dirty tracking intact
        // on error, including frees/creates that would otherwise precede a later payload read.
        let mut prepared = self.prepare(st, payloads, &tex_cands, &mesh_cands, &shaders_now)?;
        // PM2: every multimesh to look at: touched, newly (un)named, or resident (a handful; a
        // resident one's mesh RID may have changed with no multimesh entry moving).
        let mut mm_cands: BTreeSet<Id> = s.mm.keys().copied().collect();
        let mut touched = std::mem::take(&mut self.touched);
        for &id in &touched.textures {
            if st
                .textures
                .get(&id)
                .is_some_and(|e| e.kind == TextureKind::Canvas)
            {
                self.canvas_ids.insert(id);
            } else {
                self.canvas_ids.remove(&id);
            }
        }
        mm_cands.extend(touched.multimeshes.iter().copied());
        mm_cands.extend(self.multimeshes.keys().copied());
        if self.full_scan {
            mm_cands.extend(st.multimeshes.keys().copied());
        }
        // PM6a: the emitters resident after this apply, and every one to look at (resident now
        // or before: a handful; a resident one's material, mesh or subemitter RID may have
        // changed with no particles entry moving).
        let pt_now = self.pt_now(st, &s);
        let mut pt_cands: BTreeSet<Id> = pt_now.clone();
        pt_cands.extend(self.particles.keys().copied());
        pt_cands.extend(touched.particles.iter().copied());
        let mut extra_items: BTreeSet<Id> = s.items.iter().map(|(id, _)| *id).collect();
        self.commit(s, mattex_now, mm_meshes_now);
        let mut tex_rid_changed = false;
        let mut texture_kind_changed = BTreeSet::new();
        let mut canvas_bind: BTreeSet<Id> = BTreeSet::new();

        // Textures: free what left the table or became a tombstone, then the named ones.
        let free_tex: Vec<Id> = if self.full_scan {
            self.textures.keys().copied().collect()
        } else {
            touched
                .textures
                .iter()
                .copied()
                .filter(|id| self.textures.contains_key(id))
                .collect()
        };
        for id in free_tex {
            let gone = st
                .textures
                .get(&id)
                .is_none_or(|e| e.status == EntryStatus::Freed);
            // CanvasTextures and 2D textures have different RID owners. texture_replace
            // accepts only 2D RIDs; crossing that boundary needs a free and a fresh RID.
            let cross_kind = st.textures.get(&id).is_some_and(|e| {
                e.status == EntryStatus::Ok
                    && matches!(
                        e.kind,
                        TextureKind::Canvas | TextureKind::Image | TextureKind::Placeholder
                    )
                    && (e.kind == TextureKind::Canvas)
                        != (self.textures[&id].kind == TexKind::Canvas)
            });
            if !gone && !cross_kind {
                continue;
            }
            if cross_kind {
                texture_kind_changed.insert(id);
            }
            self.clear_channel_caches(id, ops);
            let t = self.textures.remove(&id).unwrap();
            self.remove_channel_user(id, t.canvas_diffuse);
            ops.op(Op::FreeRid, 1);
            ops.rid(RidRef::Texture(t.handle));
            self.freed_by_apply += 1;
            c.tex_freed += 1;
            tex_rid_changed = true;
        }
        for id in tex_cands {
            let Some(e) = st.textures.get(&id) else {
                continue;
            };
            if e.status != EntryStatus::Ok {
                continue;
            }
            match e.kind {
                // render-stream-16.md: no native viewport surface yet, so a viewport or proxy
                // entry gets no RID and a command naming it is refused as an unsupported texture
                // (`texture_for_inner`).
                TextureKind::Viewport | TextureKind::Proxy => {}
                TextureKind::Placeholder => {
                    if self
                        .textures
                        .get(&id)
                        .is_some_and(|t| t.kind == TexKind::Placeholder)
                    {
                        continue;
                    }
                    self.clear_channel_caches(id, ops);
                    if let Some(t) = self.textures.get_mut(&id) {
                        let h = t.handle;
                        t.kind = TexKind::Placeholder;
                        t.hash = None;
                        ops.op(Op::TextureReplaceWithPlaceholder, 2);
                        ops.rid(RidRef::Texture(h));
                        c.tex_replaced += 1;
                    } else {
                        let h = self.handle(2);
                        let serial = self.serial();
                        ops.op(Op::Texture2dPlaceholderCreate, 1);
                        ops.u(h);
                        self.textures.insert(
                            id,
                            TexM {
                                handle: h,
                                serial,
                                kind: TexKind::Placeholder,
                                hash: None,
                                format: "".into(),
                                width: 0,
                                height: 0,
                                mipmaps: false,
                                canvas_version: -1,
                                canvas_diffuse_serial: 0,
                                canvas_diffuse: None,
                                version: -1,
                                logical: [0, 0],
                            },
                        );
                        self.created_rids += 1;
                        c.tex_created += 1;
                        tex_rid_changed = true;
                    }
                    uploads.push(Upload {
                        id,
                        hash: None,
                        op: "placeholder",
                        data_bytes: 0,
                        encoding: None,
                    });
                }
                TextureKind::Canvas => {
                    if !self.textures.contains_key(&id) {
                        let h = self.handle(2);
                        let serial = self.serial();
                        ops.op(Op::CanvasTextureCreate, 1);
                        ops.u(h);
                        self.textures.insert(
                            id,
                            TexM {
                                handle: h,
                                serial,
                                kind: TexKind::Canvas,
                                hash: None,
                                format: "".into(),
                                width: 0,
                                height: 0,
                                mipmaps: false,
                                canvas_version: -1,
                                canvas_diffuse_serial: 0,
                                canvas_diffuse: None,
                                version: -1,
                                logical: [0, 0],
                            },
                        );
                        self.created_rids += 1;
                        c.tex_created += 1;
                        tex_rid_changed = true;
                        uploads.push(Upload {
                            id,
                            hash: None,
                            op: "canvas",
                            data_bytes: 0,
                            encoding: None,
                        });
                    }
                    // P3-CT: bound after the loop, once this apply's images exist (a diffuse
                    // can be created in the same apply under a higher id).
                    canvas_bind.insert(id);
                }
                TextureKind::Image => {
                    // G8kp: D3's choice (the base `decoded` hash unless a usable variant wins).
                    let Some(chosen) = self.delivery.select(e) else {
                        continue;
                    };
                    let hash = chosen.hash;
                    let encoding = (self.version >= 9).then_some(chosen.encoding);
                    let resident = self.textures.get(&id);
                    // D6 (G8ku): `keep` holds any payload of the current version (a variant
                    // appearing at an equal version is not refetched); `upgrade` switches.
                    if resident.is_some_and(|t| {
                        t.kind == TexKind::Image
                            && (t.hash == Some(hash)
                                || t.hash.is_some_and(|r| self.delivery.keeps(e, r, t.version)))
                    }) && !self.sab.reupload
                    {
                        if let Some(t) = self.textures.get_mut(&id) {
                            t.version = e.version;
                            // A /15 override can change with the payload kept.
                            sync_logical_size(ops, t, e.logical_size());
                        }
                        continue;
                    }
                    if self.sab.stale_texture
                        && resident
                            .is_some_and(|t| t.kind == TexKind::Image && &*t.format == "RGBA8")
                    {
                        continue;
                    }
                    let p = prepared.textures.remove(&id).expect("prepared texture");
                    let image = |ops: &mut OpBuf| {
                        ops.u(image_format(&p.format) as u32);
                        ops.i64(p.width);
                        ops.i64(p.height);
                        ops.b(p.mipmaps);
                        ops.bytes(p.data);
                    };
                    let op_name;
                    match resident {
                        None => {
                            let h = self.handle(2);
                            let serial = self.serial();
                            ops.op(Op::Texture2dCreate, 1);
                            ops.u(h);
                            image(ops);
                            self.textures.insert(
                                id,
                                TexM {
                                    handle: h,
                                    serial,
                                    kind: TexKind::Image,
                                    hash: None,
                                    format: "".into(),
                                    width: 0,
                                    height: 0,
                                    mipmaps: false,
                                    canvas_version: -1,
                                    canvas_diffuse_serial: 0,
                                    canvas_diffuse: None,
                                    version: -1,
                                    logical: [0, 0],
                                },
                            );
                            self.created_rids += 1;
                            c.tex_created += 1;
                            tex_rid_changed = true;
                            op_name = "create";
                        }
                        Some(t) => {
                            let h = t.handle;
                            if t.kind == TexKind::Image
                                && *t.format == *p.format
                                && t.width == p.width
                                && t.height == p.height
                                && t.mipmaps == p.mipmaps
                            {
                                ops.op(Op::Texture2dUpdate, 1);
                                ops.rid(RidRef::Texture(h));
                                image(ops);
                                c.tex_updated += 1;
                                op_name = "update";
                            } else {
                                self.clear_channel_caches(id, ops);
                                ops.op(Op::TextureReplaceWithImage, 2);
                                ops.rid(RidRef::Texture(h));
                                image(ops);
                                c.tex_replaced += 1;
                                op_name = "replace";
                            }
                        }
                    }
                    let t = self.textures.get_mut(&id).unwrap();
                    t.kind = TexKind::Image;
                    t.hash = Some(hash);
                    t.format = p.format.as_str().into();
                    t.width = p.width;
                    t.height = p.height;
                    t.mipmaps = p.mipmaps;
                    t.version = e.version;
                    if op_name != "update" {
                        t.logical = [p.width, p.height];
                    }
                    sync_logical_size(ops, t, e.logical_size());
                    c.upload_bytes += p.data.len() as i64;
                    uploads.push(Upload {
                        id,
                        hash: Some(hash),
                        op: op_name,
                        data_bytes: p.data.len() as i64,
                        encoding,
                    });
                }
            }
        }
        // P3-CT: bind each canvas texture looked at, and (when a texture RID appeared) each one
        // whose diffuse RID differs from the one it bound: a diffuse named only through its
        // canvas texture is created after the canvas texture's own entry was first applied.
        if tex_rid_changed {
            canvas_bind.extend(self.canvas_ids.iter().copied());
        }
        for id in canvas_bind {
            let (Some(e), Some(t)) = (st.textures.get(&id), self.textures.get(&id)) else {
                continue;
            };
            if e.kind != TextureKind::Canvas
                || e.status != EntryStatus::Ok
                || t.kind != TexKind::Canvas
            {
                continue;
            }
            let info = e
                .canvas
                .as_ref()
                .expect("a canvas texture carries `canvas`");
            let (diffuse, serial) = info
                .diffuse
                .and_then(|d| self.textures.get(&d))
                .map(|d| (RidRef::Texture(d.handle), d.serial))
                .unwrap_or((RidRef::None, 0));
            // A channel whose image was freed must be cleared even without an entry-version change.
            let rebind = serial != t.canvas_diffuse_serial;
            if t.canvas_version == e.version && !rebind {
                continue;
            }
            let h = t.handle;
            let previous_diffuse = t.canvas_diffuse;
            self.remove_channel_user(id, previous_diffuse);
            let bound_diffuse = info.diffuse.filter(|_| serial != 0);
            if let Some(diffuse_id) = bound_diffuse {
                self.canvas_channel_users
                    .entry(diffuse_id)
                    .or_default()
                    .insert(id);
            }
            ops.op(Op::CanvasTextureSetChannel, 1);
            ops.rid(RidRef::Texture(h));
            ops.u(0); // CANVAS_TEXTURE_CHANNEL_DIFFUSE
            ops.rid(diffuse);
            ops.op(Op::CanvasTextureSetFilter, 1);
            ops.rid(RidRef::Texture(h));
            ops.u(filter_index(info.filter));
            ops.op(Op::CanvasTextureSetRepeat, 1);
            ops.rid(RidRef::Texture(h));
            ops.u(repeat_index(info.repeat));
            let t = self.textures.get_mut(&id).unwrap();
            t.canvas_version = e.version;
            t.canvas_diffuse_serial = serial;
            t.canvas_diffuse = bound_diffuse;
        }

        // Meshes.
        self.apply_meshes(
            st,
            payloads,
            &mut prepared,
            ops,
            &mut c,
            &mut mesh_uploads,
            &touched,
            &mesh_cands,
        );
        // PM2: multimeshes, once their meshes are resident.
        let mm_rid_changed = self.apply_multimeshes(st, payloads, ops, &mut c, &mm_cands);
        // PM6a: emitters that stop being resident are freed before their materials may be.
        let mut pt_rid_changed = self.free_particles(ops, &mut c, &pt_cands, &pt_now);

        // Shaders, then materials.
        let mut mat_rid_changed: BTreeSet<Id> = BTreeSet::new();
        // MRA: the shaders whose RID appears, disappears or changes in apply_shaders.
        let handles_before: BTreeMap<Id, u32> =
            self.shaders.iter().map(|(id, s)| (*id, s.handle)).collect();
        self.apply_shaders(
            st,
            payloads,
            &prepared,
            ops,
            &mut c,
            &mut skipped_shaders,
            &touched,
            &shaders_now,
        );
        let mut shaders_moved: BTreeSet<Id> = touched.shaders.clone();
        for (id, h) in &handles_before {
            if self.shaders.get(id).map(|s| s.handle) != Some(*h) {
                shaders_moved.insert(*id);
            }
        }
        for (id, s) in &self.shaders {
            if handles_before.get(id) != Some(&s.handle) {
                shaders_moved.insert(*id);
            }
        }
        self.apply_materials(
            st,
            ops,
            &mut c,
            &mats_now,
            &mut mat_rid_changed,
            &touched,
            &shaders_moved,
            tex_rid_changed,
        );
        // PM6a: emitters, once their process materials and draw-pass meshes are resident.
        pt_rid_changed.extend(self.apply_particles(st, payloads, ops, &mut c, &pt_now));

        // The root viewport's defaults.
        if self.default_filter != Some(st.default_texture_filter) {
            ops.op(Op::ViewportSetDefaultFilter, 1);
            ops.u(filter_index(st.default_texture_filter));
            self.default_filter = Some(st.default_texture_filter);
        }
        if self.default_repeat != Some(st.default_texture_repeat) {
            ops.op(Op::ViewportSetDefaultRepeat, 1);
            ops.u(repeat_index(st.default_texture_repeat));
            self.default_repeat = Some(st.default_texture_repeat);
        }

        // 2. Free vanished items, then vanished canvases other than 1.
        let mut dirty: BTreeSet<Container> = BTreeSet::new();
        let free_items: Vec<Id> = if self.full_scan {
            self.items.keys().copied().collect()
        } else {
            touched
                .items
                .iter()
                .copied()
                .filter(|id| self.items.contains_key(id))
                .collect()
        };
        for id in free_items {
            if st.items.contains_key(&id) {
                continue;
            }
            let gone = self.items.remove(&id).unwrap();
            ops.op(Op::FreeRid, 1);
            ops.rid(RidRef::Item(gone.handle));
            c.freed += 1;
            self.freed_by_apply += 1;
            if let Some(p) = gone.parent {
                if let Some(list) = self.children_of(p) {
                    if let Some(at) = list.iter().position(|x| *x == id) {
                        list.remove(at);
                    }
                    dirty.insert(p);
                }
            }
            for child in gone.children {
                if let Some(ch) = self.items.get_mut(&child) {
                    ch.parent = None;
                    extra_items.insert(child);
                }
            }
        }
        let free_canvases: Vec<Id> = if self.full_scan {
            self.canvases.keys().copied().collect()
        } else {
            touched
                .canvases
                .iter()
                .copied()
                .filter(|id| self.canvases.contains_key(id))
                .collect()
        };
        for id in free_canvases {
            if id == 1 || st.canvases.contains_key(&id) {
                continue;
            }
            let gone = self.canvases.remove(&id).unwrap();
            ops.op(Op::FreeRid, 1);
            ops.rid(gone.rid);
            c.freed += 1;
            self.freed_by_apply += 1;
            for child in gone.children {
                if let Some(ch) = self.items.get_mut(&child) {
                    ch.parent = None;
                    extra_items.insert(child);
                }
            }
        }

        // 3. Create new canvases; 3b. attach, stack, transform and modulate the non-root ones;
        // then create new items.
        let canvas_ids: Vec<Id> = if self.full_scan {
            st.canvases.keys().copied().collect()
        } else {
            touched
                .canvases
                .iter()
                .copied()
                .filter(|id| st.canvases.contains_key(id))
                .collect()
        };
        for &id in &canvas_ids {
            if self.canvases.contains_key(&id) {
                continue;
            }
            let h = self.handle(1);
            ops.op(Op::CanvasCreate, 1);
            ops.u(h);
            self.canvases.insert(
                id,
                CanvasM {
                    rid: RidRef::Canvas(h),
                    owned: true,
                    children: Vec::new(),
                    attached: false,
                    layer: 0,
                    sublayer: 0,
                    xform: IDENTITY,
                    modulate: WHITE,
                },
            );
            c.created += 1;
            self.created_rids += 1;
            c.canvases_created += 1;
        }
        for &id in &canvas_ids {
            if id == 1 {
                continue;
            }
            self.apply_canvas(id, &st.canvases[&id], ops, &mut c);
        }
        let item_ids: BTreeSet<Id> = if self.full_scan {
            st.items.keys().copied().collect()
        } else {
            touched
                .items
                .iter()
                .chain(extra_items.iter())
                .copied()
                .filter(|id| st.items.contains_key(id))
                .collect()
        };
        let mut fresh: BTreeSet<Id> = BTreeSet::new();
        for &id in &item_ids {
            if self.items.contains_key(&id) {
                continue;
            }
            let h = self.handle(0);
            ops.op(Op::CanvasItemCreate, 1);
            ops.u(h);
            self.items.insert(
                id,
                ItemM {
                    handle: h,
                    parent: None,
                    children: Vec::new(),
                    xform: [0.0; 6],
                    modulate: [0.0; 4],
                    self_modulate: [0.0; 4],
                    custom_rect_floats: [0.0; 4],
                    custom_rect: false,
                    visible: true,
                    clip: false,
                    visibility_layer: 0,
                    z_index: 0,
                    z_relative: true,
                    behind: false,
                    draw_index: 0,
                    texture_filter: Filter::Default,
                    texture_repeat: Repeat::Default,
                    content_version: -1,
                    material_wire: None,
                    material_rid: None,
                    copy_to_backbuffer: None,
                    canvas_group: None,
                    use_identity_transform: false,
                    screen_skip: false,
                    use_parent_material: false,
                    instance_params: Vec::new(),
                    skipped_tex: Vec::new(),
                },
            );
            fresh.insert(id);
            c.created += 1;
            self.created_rids += 1;
        }

        // 4. Parent pass, in id order.
        for &id in &item_ids {
            let wire = container_of(&st.items[&id].parent);
            let current = self.items[&id].parent;
            if wire == current {
                continue;
            }
            let rid = RidRef::Item(self.items[&id].handle);
            let parent_rid = self.container_rid(wire);
            ops.op(Op::ItemSetParent, 1);
            ops.rid(rid);
            ops.rid(parent_rid);
            c.reparented += 1;
            if let Some(old) = current {
                if let Some(list) = self.children_of(old) {
                    if let Some(at) = list.iter().position(|x| *x == id) {
                        list.remove(at);
                    }
                }
                dirty.insert(old);
            }
            self.items.get_mut(&id).unwrap().parent = wire;
            if let Some(new) = wire {
                if let Some(list) = self.children_of(new) {
                    list.push(id);
                }
                dirty.insert(new);
            }
        }

        // 5. Order pass: canvases then items, ascending.
        let mut containers: BTreeSet<Container> = dirty;
        if self.full_scan {
            containers.extend(st.canvases.keys().map(|id| Container::Canvas(*id)));
            containers.extend(st.items.keys().map(|id| Container::Item(*id)));
        } else {
            containers.extend(canvas_ids.iter().map(|id| Container::Canvas(*id)));
            containers.extend(item_ids.iter().map(|id| Container::Item(*id)));
        }
        for key in containers {
            let wire: &[Id] = match key {
                Container::Canvas(id) => match st.canvases.get(&id) {
                    Some(c) => &c.items,
                    None => continue,
                },
                Container::Item(id) => match st.items.get(&id) {
                    Some(i) => &i.children,
                    None => continue,
                },
            };
            let current = self.children_of(key).unwrap();
            let shared = current.len().min(wire.len());
            let mut first = (0..shared).find(|&i| current[i] != wire[i]);
            if first.is_none() && current.len() != wire.len() {
                first = Some(shared);
            }
            let Some(first) = first else { continue };
            let container_rid = self.container_rid(Some(key));
            for &child in &wire[first..] {
                let child_rid = RidRef::Item(self.items[&child].handle);
                ops.op(Op::ItemSetParent, 1);
                ops.rid(child_rid);
                ops.rid(container_rid);
                c.reparented += 1;
                let current = self.children_of(key).unwrap();
                if let Some(at) = current.iter().position(|x| *x == child) {
                    current.remove(at);
                }
                current.push(child);
            }
        }

        // 6. Setters and 7. content (clip after content), for the items to visit.
        let mut visit: BTreeSet<Id> = item_ids;
        if v5 && !self.full_scan {
            for m in &mat_rid_changed {
                if let Some(set) = self.mat_items.get(m) {
                    visit.extend(set.iter().copied().filter(|id| st.items.contains_key(id)));
                }
            }
            if tex_rid_changed {
                visit.extend(
                    self.rid_param_items
                        .iter()
                        .copied()
                        .filter(|id| st.items.contains_key(id)),
                );
            }
        }
        // G8kf: an item that skipped a command for an undrawable texture replays once an apply
        // uploads that texture.
        let mut forced: BTreeSet<Id> = BTreeSet::new();
        if !self.skipped_items.is_empty() {
            for up in &uploads {
                if let Some(items) = self.skipped_items.get(&up.id) {
                    for item in items {
                        if self.items.contains_key(item) && st.items.contains_key(item) {
                            forced.insert(*item);
                        }
                    }
                }
            }
            visit.extend(forced.iter().copied());
        }
        // PM2: an item naming a multimesh made or freed here replays its content (no item entry
        // changed with it).
        // PM6a: likewise an item naming an emitter made or freed here.
        let mut rid_items: BTreeSet<Id> = BTreeSet::new();
        // A cross-kind recreation changes the RID captured by existing draw commands even
        // when their content_version stayed the same. Visit dependents only on this rare path.
        if !texture_kind_changed.is_empty() {
            for (&item, named) in &self.named {
                if named
                    .textures
                    .iter()
                    .any(|id| texture_kind_changed.contains(id))
                {
                    rid_items.insert(item);
                }
            }
        }
        for mm in &mm_rid_changed {
            rid_items.extend(self.mm_items.get(mm).into_iter().flatten().copied());
        }
        for p in &pt_rid_changed {
            rid_items.extend(self.pt_items.get(p).into_iter().flatten().copied());
        }
        for item in &rid_items {
            if self.items.contains_key(item) && st.items.contains_key(item) {
                forced.insert(*item);
                visit.insert(*item);
            }
        }
        if let Some(skip) = &mut self.skip_readers {
            let hashes = |id| self.textures.get(&id).and_then(|t| t.hash);
            let mesh = |id| {
                use render_stream_core::apply::{geom, payloads::{mesh_geometry, MeshBuffers}};
                let native = self.meshes.get(&id)?;
                let surfaces = if let Some(dynamic) = payloads.dynamic.get(id) {
                    dynamic.surfaces.iter().cloned().collect::<Option<Vec<_>>>()?
                } else {
                    native.surfaces.iter().map(|s| mesh_geometry(s.layout.primitive,
                        s.layout.format, s.aabb, s.layout.vertex_count as usize,
                        s.layout.index_count as usize, MeshBuffers { vertex: &s.bufs[0],
                            attribute: &s.bufs[1], skin: &s.bufs[2], index: &s.bufs[3],
                            uv_scale: s.uv_scale }).ok()).collect::<Option<Vec<_>>>()?
                };
                let rect = |a: [f32; 6]| [a[0], a[1], a[3], a[4]];
                let bounds = if let Some(a) = native.custom_aabb { rect(a) } else {
                    surfaces.iter().map(|s| rect(s.aabb)).reduce(|a, b| geom::merge(&a, &b))?
                };
                Some((surfaces, bounds))
            };
            // Residency changes can select a different payload without a wire texture edit.
            touched.textures.extend(uploads.iter().map(|up| up.id));
            skip.update(st, &touched, self.full_scan, payloads, &hashes, &mesh,
                self.skip_viewport, self.skip_cull_mask);
            visit.extend(skip.changed.iter().copied().filter(|id| st.items.contains_key(id)));
        }
        for id in visit {
            self.apply_item(
                st,
                id,
                fresh.contains(&id),
                forced.contains(&id),
                ops,
                &mut c,
                &mut unsupported,
            );
        }

        // 8. Canvas 1 transform; 9. canvas 1 modulate.
        let root = &st.canvases[&1];
        if self.root_xform.is_none_or(|x| !feq(&x, &root.xform)) {
            ops.op(Op::ViewportSetCanvasTransform, 1);
            ops.rid(RidRef::RootCanvas);
            ops.fs(&root.xform);
            self.root_xform = Some(root.xform);
        }
        if v5 && !feq(&root.modulate, &self.root_modulate) {
            if !self.sab.ignore_canvas_modulate {
                ops.op(Op::CanvasSetModulate, 1);
                ops.rid(RidRef::RootCanvas);
                ops.fs(&root.modulate);
                c.modulate_sets += 1;
            }
            self.root_modulate = root.modulate;
        }

        let calls = (ops.rs_calls - ops_before) as i64;
        self.rs_calls += calls;
        write_stats(
            stats,
            &c,
            calls,
            &unsupported,
            &uploads,
            &mesh_uploads,
            &skipped_shaders,
            self.summary_uploads,
        );
        if let Some(skip) = &self.skip_readers {
            let n = u32::from_le_bytes(stats.out[1..5].try_into().unwrap());
            stats.out[1..5].copy_from_slice(&(n + 7).to_le_bytes());
            for (key, value) in [("skip_readers_considered", skip.considered()),
                ("skip_readers_evaluated", skip.evaluated),
                ("skip_readers_hidden", skip.hidden.len()), ("skip_occluder_proofs", skip.proofs),
                ("skip_claims_computed", skip.claims_computed),
                ("skip_dirty_seen", skip.dirty_seen),
                ("skip_dirty_local_rejects", skip.dirty_local_rejects)] {
                stats.key(key); stats.int(value as i64);
            }
        }
        Ok(())
    }

    fn apply_canvas(&mut self, id: Id, wire: &Canvas, ops: &mut OpBuf, c: &mut Counters) {
        let sab_stacking = self.sab.ignore_canvas_stacking;
        let v5 = self.version >= 5;
        let st = self.canvases.get_mut(&id).unwrap();
        let rid = st.rid;
        if wire.attached && !st.attached {
            ops.op(Op::ViewportAttachCanvas, 1);
            ops.rid(rid);
            c.canvas_attach += 1;
            st.attached = true;
            st.layer = 0;
            st.sublayer = 0;
            st.xform = IDENTITY;
        } else if !wire.attached && st.attached {
            ops.op(Op::ViewportRemoveCanvas, 1);
            ops.rid(rid);
            c.canvas_attach += 1;
            st.attached = false;
        }
        if st.attached {
            if (wire.layer != st.layer || wire.sublayer != st.sublayer) && !sab_stacking {
                ops.op(Op::ViewportSetCanvasStacking, 1);
                ops.rid(rid);
                ops.i64(wire.layer);
                ops.i64(wire.sublayer);
                c.canvas_stacking_sets += 1;
                st.layer = wire.layer;
                st.sublayer = wire.sublayer;
            }
            if !feq(&wire.xform, &st.xform) {
                ops.op(Op::ViewportSetCanvasTransform, 1);
                ops.rid(rid);
                ops.fs(&wire.xform);
                st.xform = wire.xform;
            }
        }
        if v5 && !feq(&wire.modulate, &st.modulate) {
            ops.op(Op::CanvasSetModulate, 1);
            ops.rid(rid);
            ops.fs(&wire.modulate);
            st.modulate = wire.modulate;
        }
    }

    #[allow(clippy::too_many_arguments)]
    fn apply_meshes(
        &mut self,
        st: &ResolvedState,
        payloads: &Payloads,
        prepared: &mut Prepared,
        ops: &mut OpBuf,
        c: &mut Counters,
        uploads: &mut MeshUploadRows,
        touched: &Touched,
        cands: &[Id],
    ) {
        let free: Vec<Id> = if self.full_scan {
            self.meshes.keys().copied().collect()
        } else {
            touched
                .meshes
                .iter()
                .copied()
                .filter(|id| self.meshes.contains_key(id))
                .collect()
        };
        for id in free {
            // W11d: a mesh that turns dynamic (or back) keeps its RID and is rebuilt in place, so
            // the items drawing it need no replay.
            let gone = st
                .meshes
                .get(&id)
                .is_none_or(|e| e.status == EntryStatus::Freed);
            if !gone {
                continue;
            }
            let m = self.meshes.remove(&id).unwrap();
            ops.op(Op::FreeRid, 1);
            ops.rid(RidRef::Mesh(m.handle));
            self.freed_by_apply += 1;
            c.meshes_freed += 1;
            uploads.push(|| MeshUpload {
                id,
                op: "free",
                surfaces: vec![],
                buffers: vec![],
                bytes: 0,
            });
        }
        for &id in cands {
            let Some(e) = st.meshes.get(&id) else {
                continue;
            };
            if e.status != EntryStatus::Ok {
                continue;
            }
            if e.is_dynamic() {
                self.apply_dynamic_mesh(id, e, payloads, ops, c, uploads);
                continue;
            }
            let wire_hashes: Vec<Hash> = e.surfaces.iter().filter_map(|s| s.hash).collect();
            let mut decoded: Vec<SurfaceBytes> = Vec::with_capacity(wire_hashes.len());
            for (k, h) in wire_hashes.iter().enumerate() {
                let kept = self
                    .meshes
                    .get(&id)
                    .filter(|m| m.hashes.get(k) == Some(h))
                    .and_then(|m| m.surfaces.get(k))
                    .cloned();
                match kept {
                    Some(s) => decoded.push(s),
                    None => decoded.push(SurfaceBytes::of(
                        &prepared.meshes.remove(&(id, k)).expect("prepared mesh"),
                    )),
                }
            }
            let layouts: Vec<Layout> = decoded.iter().map(|s| s.layout.clone()).collect();
            let custom_aabb = e.custom_aabb;
            let rebuild = match self.meshes.get(&id) {
                None => true,
                // W11d: a mesh last built from dynamic bodies has no hashed surfaces to diff.
                Some(m) => m.layouts != layouts || !m.serials.is_empty(),
            };
            if rebuild {
                let op_name = if !self.meshes.contains_key(&id) {
                    let h = self.handle(3);
                    ops.op(Op::MeshCreate, 1);
                    ops.u(h);
                    self.created_rids += 1;
                    self.meshes.insert(
                        id,
                        MeshM {
                            handle: h,
                            hashes: vec![],
                            layouts: vec![],
                            surfaces: vec![],
                            custom_aabb: None,
                            serials: vec![],
                            index_bytes: vec![],
                        },
                    );
                    c.meshes_created += 1;
                    "create"
                } else {
                    let h = self.meshes[&id].handle;
                    ops.op(Op::MeshClear, 1);
                    ops.rid(RidRef::Mesh(h));
                    c.meshes_rebuilt += 1;
                    "rebuild"
                };
                let h = self.meshes[&id].handle;
                let mut added = Vec::new();
                let mut built = 0i64;
                for (k, s) in decoded.iter().enumerate() {
                    if self.sab.drop_mesh_surface && k == 1 {
                        continue;
                    }
                    ops.op(Op::MeshAddSurface, 1);
                    ops.rid(RidRef::Mesh(h));
                    ops.u(primitive_index(s.layout.primitive));
                    ops.i64(s.layout.format);
                    ops.i64(s.layout.vertex_count);
                    ops.i64(s.layout.index_count);
                    ops.fs(&s.aabb);
                    ops.fs(&s.uv_scale);
                    for b in &s.bufs {
                        ops.bytes(b);
                    }
                    if uploads.rows.is_some() {
                        added.push(k as i64);
                    }
                    built += s.data_bytes();
                }
                let m = self.meshes.get_mut(&id).unwrap();
                m.hashes = wire_hashes;
                m.layouts = layouts;
                m.surfaces = decoded;
                m.serials.clear();
                m.index_bytes.clear();
                c.mesh_upload_bytes += built;
                uploads.push(|| MeshUpload {
                    id,
                    op: op_name,
                    surfaces: added,
                    buffers: vec![],
                    bytes: built,
                });
                let differs = m.custom_aabb.is_none_or(|a| !feq(&a, &custom_aabb));
                if op_name == "create" || differs {
                    m.custom_aabb = Some(custom_aabb);
                    ops.op(Op::MeshSetCustomAabb, 1);
                    ops.rid(RidRef::Mesh(h));
                    ops.fs(&custom_aabb);
                    if op_name == "rebuild" {
                        uploads.push(|| MeshUpload {
                            id,
                            op: "custom_aabb",
                            surfaces: vec![],
                            buffers: vec![],
                            bytes: 0,
                        });
                    }
                }
                continue;
            }
            let h = self.meshes[&id].handle;
            for (k, wh) in wire_hashes.iter().enumerate() {
                if self.meshes[&id].hashes[k] == *wh {
                    continue;
                }
                if self.sab.stale_mesh {
                    continue;
                }
                if self.sab.drop_mesh_surface && k == 1 {
                    let m = self.meshes.get_mut(&id).unwrap();
                    m.hashes[k] = *wh;
                    m.surfaces[k] = decoded[k].clone();
                    continue;
                }
                let mut changed = Vec::new();
                let mut surface_bytes = 0i64;
                const NAMES: [&str; 4] = ["vertex", "attribute", "skin", "index"];
                for (b, name) in NAMES.iter().enumerate() {
                    let new = &decoded[k].bufs[b];
                    if self.meshes[&id].surfaces[k].bufs[b] == *new {
                        continue;
                    }
                    ops.op(Op::MeshSurfaceUpdateRegion, 1);
                    ops.rid(RidRef::Mesh(h));
                    ops.u(b as u32);
                    ops.u(k as u32);
                    ops.bytes(new);
                    c.surface_updates += 1;
                    if uploads.rows.is_some() {
                        changed.push(*name);
                    }
                    surface_bytes += new.len() as i64;
                }
                let m = self.meshes.get_mut(&id).unwrap();
                m.hashes[k] = *wh;
                m.surfaces[k] = decoded[k].clone();
                c.mesh_upload_bytes += surface_bytes;
                uploads.push(|| MeshUpload {
                    id,
                    op: "update",
                    surfaces: vec![k as i64],
                    buffers: changed,
                    bytes: surface_bytes,
                });
            }
            let m = self.meshes.get_mut(&id).unwrap();
            if m.custom_aabb.is_none_or(|a| !feq(&a, &custom_aabb)) {
                m.custom_aabb = Some(custom_aabb);
                ops.op(Op::MeshSetCustomAabb, 1);
                ops.rid(RidRef::Mesh(h));
                ops.fs(&custom_aabb);
                uploads.push(|| MeshUpload {
                    id,
                    op: "custom_aabb",
                    surfaces: vec![],
                    buffers: vec![],
                    bytes: 0,
                });
            }
        }
    }

    /// W11d (render-stream-11.md "Receivers", W11c's residency rule): one named `ok` dynamic mesh,
    /// drawn from its newest bodies (`Payloads::dynamic`). `create` when it is not resident;
    /// `rebuild` (`mesh_clear` plus `mesh_add_surface`, the same RID) when it was built from hashed
    /// surfaces, or a surface's layout (primitive, format, counts, buffer sizes, the body's AABB
    /// and uv_scale) or a moved body's index bytes changed; otherwise one `update` per surface
    /// whose body moved since it was built: `mesh_surface_update_vertex_region` and
    /// `_attribute_region` (and `_skin_region` when the format has one) at offset 0, in place. The
    /// AABB is in the layout because a region upload keeps the surface's old one (Godot's canvas
    /// culls a mesh command by `mesh_get_aabb`); the capture keeps a surface's add-time AABB, so
    /// it moves only with a rebuild on the host too. `drop-mesh-surface` acts as on a hashed mesh;
    /// `stale-mesh` does not apply (the receiver sabotage `stale-dynamic-rx` skips the ingest).
    fn apply_dynamic_mesh(
        &mut self,
        id: Id,
        e: &Mesh,
        payloads: &Payloads,
        ops: &mut OpBuf,
        c: &mut Counters,
        uploads: &mut MeshUploadRows,
    ) {
        let n = e.surfaces.len();
        let Some(dm) = payloads.dynamic.get(id) else {
            c.meshes_dynamic_undrawn += 1;
            return;
        };
        let geos: Vec<&MeshGeometry> = dm.surfaces.iter().take(n).flatten().collect();
        if geos.len() != n || dm.serials.len() < n {
            c.meshes_dynamic_undrawn += 1;
            return;
        }
        let layouts: Vec<Layout> = geos.iter().map(|g| layout_of_geometry(g)).collect();
        let custom_aabb = e.custom_aabb;
        let rebuild = match self.meshes.get(&id) {
            None => true,
            Some(m) => {
                m.serials.is_empty()
                    || m.layouts != layouts
                    || (0..n).any(|k| {
                        m.serials[k] != dm.serials[k]
                            && m.index_bytes
                                .get(k)
                                .is_none_or(|b| b != &geos[k].buffers[3])
                    })
            }
        };
        if rebuild {
            let op_name = if !self.meshes.contains_key(&id) {
                let h = self.handle(3);
                ops.op(Op::MeshCreate, 1);
                ops.u(h);
                self.created_rids += 1;
                self.meshes.insert(
                    id,
                    MeshM {
                        handle: h,
                        hashes: vec![],
                        layouts: vec![],
                        surfaces: vec![],
                        custom_aabb: None,
                        serials: vec![],
                        index_bytes: vec![],
                    },
                );
                c.meshes_created += 1;
                "create"
            } else {
                let h = self.meshes[&id].handle;
                ops.op(Op::MeshClear, 1);
                ops.rid(RidRef::Mesh(h));
                c.meshes_rebuilt += 1;
                "rebuild"
            };
            let h = self.meshes[&id].handle;
            let mut added = Vec::new();
            let mut built = 0i64;
            for (k, g) in geos.iter().enumerate() {
                if self.sab.drop_mesh_surface && k == 1 {
                    continue;
                }
                let aabb = g.layout.aabb_bits.map(f32::from_bits);
                let uv_scale = g.layout.uv_scale_bits.map(f32::from_bits);
                ops.op(Op::MeshAddSurface, 1);
                ops.rid(RidRef::Mesh(h));
                ops.u(primitive_index(g.layout.primitive));
                ops.i64(g.layout.format);
                ops.i64(g.layout.vertex_count as i64);
                ops.i64(g.layout.index_count as i64);
                ops.fs(&aabb);
                ops.fs(&uv_scale);
                for b in &g.buffers {
                    ops.bytes(b);
                }
                if uploads.rows.is_some() {
                    added.push(k as i64);
                }
                built += g.data_bytes() as i64;
            }
            let m = self.meshes.get_mut(&id).unwrap();
            m.hashes.clear();
            m.surfaces.clear();
            m.layouts = layouts;
            m.serials = dm.serials[..n].to_vec();
            m.index_bytes = geos.iter().map(|g| g.buffers[3].clone()).collect();
            c.mesh_upload_bytes += built;
            uploads.push(|| MeshUpload {
                id,
                op: op_name,
                surfaces: added,
                buffers: vec![],
                bytes: built,
            });
            let differs = m.custom_aabb.is_none_or(|a| !feq(&a, &custom_aabb));
            if op_name == "create" || differs {
                m.custom_aabb = Some(custom_aabb);
                ops.op(Op::MeshSetCustomAabb, 1);
                ops.rid(RidRef::Mesh(h));
                ops.fs(&custom_aabb);
                if op_name == "rebuild" {
                    uploads.push(|| MeshUpload {
                        id,
                        op: "custom_aabb",
                        surfaces: vec![],
                        buffers: vec![],
                        bytes: 0,
                    });
                }
            }
            return;
        }
        let h = self.meshes[&id].handle;
        const NAMES: [&str; 3] = ["vertex", "attribute", "skin"];
        for (k, g) in geos.iter().enumerate() {
            if self.meshes[&id].serials[k] == dm.serials[k] {
                continue;
            }
            self.meshes.get_mut(&id).unwrap().serials[k] = dm.serials[k];
            if self.sab.drop_mesh_surface && k == 1 {
                continue;
            }
            let mut changed = Vec::new();
            let mut surface_bytes = 0i64;
            for (b, name) in NAMES.iter().enumerate() {
                let buf = &g.buffers[b];
                if buf.is_empty() {
                    continue;
                }
                ops.op(Op::MeshSurfaceUpdateRegion, 1);
                ops.rid(RidRef::Mesh(h));
                ops.u(b as u32);
                ops.u(k as u32);
                ops.bytes(buf);
                c.surface_updates += 1;
                if uploads.rows.is_some() {
                    changed.push(*name);
                }
                surface_bytes += buf.len() as i64;
            }
            c.mesh_upload_bytes += surface_bytes;
            uploads.push(|| MeshUpload {
                id,
                op: "update",
                surfaces: vec![k as i64],
                buffers: changed,
                bytes: surface_bytes,
            });
        }
        let m = self.meshes.get_mut(&id).unwrap();
        if m.custom_aabb.is_none_or(|a| !feq(&a, &custom_aabb)) {
            m.custom_aabb = Some(custom_aabb);
            ops.op(Op::MeshSetCustomAabb, 1);
            ops.rid(RidRef::Mesh(h));
            ops.fs(&custom_aabb);
            uploads.push(|| MeshUpload {
                id,
                op: "custom_aabb",
                surfaces: vec![],
                buffers: vec![],
                bytes: 0,
            });
        }
    }

    /// PM2 (render-stream-11.md "As built (PM2)"): the multimeshes in `cands`. A named `ok` entry
    /// is resident: `multimesh_create`, then, each only when it differs from what this planner
    /// last sent, `multimesh_allocate_data` (TRANSFORM_2D; an identical shape is a no-op on GLES3,
    /// a new one zeroes the buffer and clamps `visible`), `multimesh_set_mesh` (the mesh's RID, or
    /// `RID()` when it is not resident), `multimesh_set_custom_aabb`,
    /// `multimesh_set_visible_instances` and `multimesh_set_buffer` (the newest ingested buffer,
    /// when its serial moved). Anything else resident is freed. Returns the multimeshes whose RID
    /// was made or freed, whose items replay.
    fn apply_multimeshes(
        &mut self,
        st: &ResolvedState,
        payloads: &Payloads,
        ops: &mut OpBuf,
        c: &mut Counters,
        cands: &BTreeSet<Id>,
    ) -> BTreeSet<Id> {
        let mut changed = BTreeSet::new();
        for &id in cands {
            let e = st.multimeshes.get(&id);
            let want = !self.sab.undrawn_multimesh
                && count(&self.mm_count, id) > 0
                && e.is_some_and(|e| e.status == EntryStatus::Ok);
            if !want {
                if let Some(m) = self.multimeshes.remove(&id) {
                    ops.op(Op::FreeRid, 1);
                    ops.rid(RidRef::Multimesh(m.handle));
                    self.freed_by_apply += 1;
                    c.mm_freed += 1;
                    changed.insert(id);
                }
                continue;
            }
            let e = e.unwrap();
            if !self.multimeshes.contains_key(&id) {
                let h = self.handle(3);
                ops.op(Op::MultimeshCreate, 1);
                ops.u(h);
                self.created_rids += 1;
                c.mm_created += 1;
                changed.insert(id);
                self.multimeshes.insert(
                    id,
                    MultimeshM {
                        handle: h,
                        shape: None,
                        mesh: None,
                        aabb: [0.0; 6],
                        visible: -1,
                        serial: 0,
                    },
                );
            }
            let mesh = e
                .mesh
                .filter(|mid| {
                    st.meshes
                        .get(mid)
                        .is_some_and(|me| me.status == EntryStatus::Ok)
                })
                .and_then(|mid| self.meshes.get(&mid))
                .map(|me| me.handle);
            let m = self.multimeshes.get_mut(&id).unwrap();
            let rid = RidRef::Multimesh(m.handle);
            let shape = (e.instances, e.colors, e.custom);
            if m.shape != Some(shape) {
                ops.op(Op::MultimeshAllocate, 1);
                ops.rid(rid);
                ops.i64(e.instances);
                ops.b(e.colors);
                ops.b(e.custom);
                c.mm_allocations += 1;
                m.shape = Some(shape);
                // GLES3: a new shape zeroes the buffer and clamps a non-negative `visible`.
                m.serial = 0;
                if m.visible >= 0 {
                    m.visible = m.visible.min(e.instances);
                }
            }
            if m.mesh != mesh {
                ops.op(Op::MultimeshSetMesh, 1);
                ops.rid(rid);
                ops.rid(mesh.map(RidRef::Mesh).unwrap_or(RidRef::None));
                c.mm_mesh_sets += 1;
                m.mesh = mesh;
            }
            let aabb = e.custom_aabb.unwrap_or([0.0; 6]);
            if !feq(&aabb, &m.aabb) {
                ops.op(Op::MultimeshSetCustomAabb, 1);
                ops.rid(rid);
                ops.fs(&aabb);
                c.mm_aabb_sets += 1;
                m.aabb = aabb;
            }
            if let Some(b) = payloads.multimeshes.get(id) {
                if b.serial != m.serial {
                    if !b.bytes.is_empty() {
                        ops.op(Op::MultimeshSetBuffer, 1);
                        ops.rid(rid);
                        ops.bytes(&b.bytes);
                        c.mm_buffer_sets += 1;
                        c.mm_buffer_bytes += b.bytes.len() as i64;
                    }
                    m.serial = b.serial;
                }
            }
            if m.visible != e.visible {
                ops.op(Op::MultimeshSetVisibleInstances, 1);
                ops.rid(rid);
                ops.i64(e.visible);
                c.mm_visible_sets += 1;
                m.visible = e.visible;
            }
        }
        changed
    }

    /// PM6a (render-stream-12.md "As built (PM6a)"): frees every resident emitter in `cands` that
    /// `now` no longer holds (its entry left the table, turned `freed`/`unsupported`, or nothing
    /// names it). Runs before shaders and materials, so an emitter never outlives its process
    /// material. Returns the emitters freed.
    fn free_particles(
        &mut self,
        ops: &mut OpBuf,
        c: &mut Counters,
        cands: &BTreeSet<Id>,
        now: &BTreeSet<Id>,
    ) -> BTreeSet<Id> {
        let mut changed = BTreeSet::new();
        for &id in cands {
            if now.contains(&id) {
                continue;
            }
            if let Some(m) = self.particles.remove(&id) {
                ops.op(Op::FreeRid, 1);
                ops.rid(RidRef::Particles(m.handle));
                self.freed_by_apply += 1;
                c.pt_freed += 1;
                changed.insert(id);
            }
        }
        changed
    }

    /// FOG-T: whether the emitter's process material names the synthetic process-shader
    /// placeholder (an engine whose ParticleProcessMaterial assigns its shader outside
    /// `get_rid()`). The GL receiver cannot reconstruct the RD-only process shader from its empty
    /// `process()`, so such an emitter is not drawn (GSW's builtin-driven simulation draws the same
    /// emitter as a handful of tiny, near-invisible particles).
    fn synthetic_emitter(&self, st: &ResolvedState, id: Id) -> bool {
        st.particles
            .get(&id)
            .and_then(|p| p.process_material)
            .and_then(|m| st.materials.get(&m))
            .and_then(|m| m.shader)
            .is_some_and(|s| self.synthetic_shaders.contains(&s))
    }

    /// PM6a (render-stream-12.md "As built (PM6a)"): the resident emitters `now`. Each new one is
    /// `particles_create`d, then every emitter is configured in the order the wire prescribes
    /// ("The emit list"): the setters whose value differs from what this planner last sent (all
    /// of them once after the create), `particles_set_seed`, the process material, draw passes
    /// and subemitter (by the RIDs resident now), then `particles_restart` once if `restarts`
    /// moved since the last apply, `particles_request_process_time` if `process_requests` moved,
    /// and the accepted `particle_emits` naming it, in order. Returns the emitters made.
    fn apply_particles(
        &mut self,
        st: &ResolvedState,
        payloads: &Payloads,
        ops: &mut OpBuf,
        c: &mut Counters,
        now: &BTreeSet<Id>,
    ) -> BTreeSet<Id> {
        let mut made = BTreeSet::new();
        for &id in now {
            // FOG-T: not drawn (see `synthetic_emitter`). A previously made one is freed.
            if self.synthetic_emitter(st, id) {
                if let Some(m) = self.particles.remove(&id) {
                    ops.op(Op::FreeRid, 1);
                    ops.rid(RidRef::Particles(m.handle));
                    self.freed_by_apply += 1;
                    c.pt_freed += 1;
                }
                c.pt_synthetic_skipped += 1;
                continue;
            }
            if self.particles.contains_key(&id) {
                continue;
            }
            let h = self.handle(3);
            ops.op(Op::ParticlesCreate, 1);
            ops.u(h);
            self.created_rids += 1;
            c.pt_created += 1;
            made.insert(id);
            let e = &st.particles[&id];
            self.particles.insert(
                id,
                ParticlesM {
                    handle: h,
                    last: None,
                    material: None,
                    passes: Vec::new(),
                    sub: None,
                    // A new emitter restarts once if the host's ever did (every GPUParticles2D
                    // constructor does), but never replays an old process request: a joiner's
                    // emitter starts fresh.
                    restarts: 0,
                    process_requests: e.process_requests,
                },
            );
        }
        for &id in now {
            if self.synthetic_emitter(st, id) {
                continue;
            }
            let e = &st.particles[&id];
            let Some(f) = e.floats.as_ref() else { continue };
            let material = e
                .process_material
                .filter(|m| {
                    st.materials
                        .get(m)
                        .is_some_and(|x| x.status == EntryStatus::Ok)
                })
                .and_then(|m| self.materials.get(&m))
                .map(|m| m.handle);
            let passes: Vec<Option<u32>> = e
                .draw_passes
                .iter()
                .map(|p| {
                    p.filter(|mid| {
                        st.meshes
                            .get(mid)
                            .is_some_and(|me| me.status == EntryStatus::Ok)
                    })
                    .and_then(|mid| self.meshes.get(&mid))
                    .map(|me| me.handle)
                })
                .collect();
            let sub = e
                .subemitter
                .filter(|p| *p != id)
                .and_then(|p| self.particles.get(&p))
                .map(|p| p.handle);
            let sab = self.sab;
            let m = self.particles.get_mut(&id).unwrap();
            let rid = RidRef::Particles(m.handle);
            let last = m.last.take();
            let lf = last.as_ref().and_then(|l| l.floats.as_ref());
            let mut n = 0i64;
            let mut set_b = |ops: &mut OpBuf, which: u32, v: bool, old: Option<bool>| {
                if old != Some(v) {
                    ops.op(Op::ParticlesSetBool, 1);
                    ops.rid(rid);
                    ops.u(which);
                    ops.b(v);
                    n += 1;
                }
            };
            set_b(ops, ops::PT_BOOL_EMITTING, e.emitting, last.as_ref().map(|l| l.emitting));
            set_b(ops, ops::PT_BOOL_ONE_SHOT, e.one_shot, last.as_ref().map(|l| l.one_shot));
            set_b(ops, ops::PT_BOOL_INTERPOLATE, e.interpolate, last.as_ref().map(|l| l.interpolate));
            set_b(
                ops,
                ops::PT_BOOL_FRACTIONAL_DELTA,
                e.fractional_delta,
                last.as_ref().map(|l| l.fractional_delta),
            );
            set_b(ops, ops::PT_BOOL_LOCAL, e.local, last.as_ref().map(|l| l.local));
            let mut set_i = |ops: &mut OpBuf, which: u32, v: i64, old: Option<i64>| {
                if old != Some(v) {
                    ops.op(Op::ParticlesSetInt, 1);
                    ops.rid(rid);
                    ops.u(which);
                    ops.i64(v);
                    n += 1;
                }
            };
            set_i(ops, ops::PT_INT_MODE, pt_mode(e), last.as_ref().map(pt_mode));
            set_i(ops, ops::PT_INT_AMOUNT, e.amount, last.as_ref().map(|l| l.amount));
            set_i(ops, ops::PT_INT_FIXED_FPS, e.fixed_fps, last.as_ref().map(|l| l.fixed_fps));
            set_i(ops, ops::PT_INT_DRAW_ORDER, pt_order(e), last.as_ref().map(pt_order));
            set_i(ops, ops::PT_INT_TRANSFORM_ALIGN, pt_align(e), last.as_ref().map(pt_align));
            // Floats by bit pattern (the wire's `version` rule): an identical re-set is not sent.
            let mut set_f = |ops: &mut OpBuf, which: u32, v: f32, old: Option<f32>| {
                if old.map(f32::to_bits) != Some(v.to_bits()) {
                    ops.op(Op::ParticlesSetFloat, 1);
                    ops.rid(rid);
                    ops.u(which);
                    ops.f(v);
                    n += 1;
                }
            };
            set_f(ops, ops::PT_FLOAT_AMOUNT_RATIO, f.amount_ratio, lf.map(|l| l.amount_ratio));
            set_f(ops, ops::PT_FLOAT_LIFETIME, f.lifetime, lf.map(|l| l.lifetime));
            set_f(
                ops,
                ops::PT_FLOAT_PRE_PROCESS_TIME,
                f.pre_process_time,
                lf.map(|l| l.pre_process_time),
            );
            set_f(ops, ops::PT_FLOAT_EXPLOSIVENESS, f.explosiveness, lf.map(|l| l.explosiveness));
            set_f(ops, ops::PT_FLOAT_RANDOMNESS, f.randomness, lf.map(|l| l.randomness));
            set_f(ops, ops::PT_FLOAT_SPEED_SCALE, f.speed_scale, lf.map(|l| l.speed_scale));
            set_f(
                ops,
                ops::PT_FLOAT_COLLISION_BASE_SIZE,
                f.collision_base_size,
                lf.map(|l| l.collision_base_size),
            );
            set_f(ops, ops::PT_FLOAT_INTERP_TO_END, f.interp_to_end, lf.map(|l| l.interp_to_end));
            let bits = |a: &[f32], b: &[f32]| {
                a.len() == b.len() && a.iter().zip(b).all(|(x, y)| x.to_bits() == y.to_bits())
            };
            if !lf.is_some_and(|l| bits(&l.custom_aabb, &f.custom_aabb)) {
                ops.op(Op::ParticlesSetCustomAabb, 1);
                ops.rid(rid);
                ops.fs(&f.custom_aabb);
                n += 1;
            }
            if !lf.is_some_and(|l| bits(&l.emission_transform, &f.emission_transform)) {
                ops.op(Op::ParticlesSetEmissionTransform, 1);
                ops.rid(rid);
                ops.fs(&f.emission_transform);
                n += 1;
            }
            if !lf.is_some_and(|l| bits(&l.emitter_velocity, &f.emitter_velocity)) {
                ops.op(Op::ParticlesSetEmitterVelocity, 1);
                ops.rid(rid);
                ops.fs(&f.emitter_velocity);
                n += 1;
            }
            if last.as_ref().map(|l| l.trails) != Some(e.trails)
                || lf.is_none_or(|l| l.trail_length.to_bits() != f.trail_length.to_bits())
            {
                // RD rejects these lengths even when trails are disabled. Keep the observed
                // state as the diff baseline, but do not send a setter the renderer ignores.
                if f.trail_length < 0.01 - 1e-5 {
                    c.pt_trails_skipped += 1;
                } else {
                    ops.op(Op::ParticlesSetTrails, 1);
                    ops.rid(rid);
                    ops.b(e.trails);
                    ops.f(f.trail_length);
                    n += 1;
                }
            }
            // The wire carries no poses while trails are off (PM5 rule 4) but the host keeps
            // them; the receiver keeps what it set too, so an empty list is never sent.
            let poses: Vec<f32> = f.trail_poses.iter().flatten().copied().collect();
            let old_poses: Option<Vec<f32>> =
                lf.map(|l| l.trail_poses.iter().flatten().copied().collect());
            if !poses.is_empty() && !old_poses.is_some_and(|o| bits(&o, &poses)) {
                ops.op(Op::ParticlesSetTrailBindPoses, 1);
                ops.rid(rid);
                ops.farray(&poses, 12);
                n += 1;
            }
            c.pt_setters += n;
            if last.as_ref().map(|l| l.seed) != Some(e.seed) {
                ops.op(Op::ParticlesSetSeed, 1);
                ops.rid(rid);
                ops.i64(e.seed as i64);
                c.pt_seed_sets += 1;
            }
            if last.is_none() || m.material != material {
                ops.op(Op::ParticlesSetRid, 1);
                ops.rid(rid);
                ops.u(ops::PT_RID_PROCESS_MATERIAL);
                ops.rid(material.map(RidRef::Material).unwrap_or(RidRef::None));
                m.material = material;
                c.pt_material_sets += 1;
            }
            if m.passes.len() != passes.len() || last.is_none() {
                ops.op(Op::ParticlesSetDrawPasses, 1);
                ops.rid(rid);
                ops.i64(passes.len() as i64);
                // GLES3 resizes its pass list, keeping what is set.
                m.passes.resize(passes.len(), None);
                c.pt_draw_pass_sets += 1;
            }
            for (k, want) in passes.iter().enumerate() {
                if m.passes[k] != *want || (last.is_none() && want.is_some()) {
                    ops.op(Op::ParticlesSetDrawPassMesh, 1);
                    ops.rid(rid);
                    ops.i64(k as i64);
                    ops.rid(want.map(RidRef::Mesh).unwrap_or(RidRef::None));
                    m.passes[k] = *want;
                    c.pt_draw_pass_sets += 1;
                }
            }
            if m.sub != sub {
                ops.op(Op::ParticlesSetRid, 1);
                ops.rid(rid);
                ops.u(ops::PT_RID_SUBEMITTER);
                ops.rid(sub.map(RidRef::Particles).unwrap_or(RidRef::None));
                m.sub = sub;
                c.pt_subemitter_sets += 1;
            }
            if e.restarts > m.restarts {
                if !sab.drop_particles_restart {
                    ops.op(Op::ParticlesRestart, 1);
                    ops.rid(rid);
                    c.pt_restarts += 1;
                }
                m.restarts = e.restarts;
            }
            if e.process_requests > m.process_requests {
                ops.op(Op::ParticlesSetFloat, 1);
                ops.rid(rid);
                ops.u(ops::PT_FLOAT_REQUEST_PROCESS_TIME);
                ops.f(f.request_process_time);
                m.process_requests = e.process_requests;
                c.pt_process_requests += 1;
            }
            for em in payloads.particle_emits.iter().filter(|x| x.particles == id) {
                if sab.ignore_particle_emits {
                    c.pt_emits_dropped += 1;
                    continue;
                }
                ops.op(Op::ParticlesEmit, 1);
                ops.rid(rid);
                ops.fs(&em.transform);
                ops.fs(&em.velocity);
                ops.fs(&em.color);
                ops.fs(&em.custom);
                ops.i64(em.flags as i64);
                c.pt_emits += 1;
            }
            m.last = Some(e.clone());
        }
        // Emits naming an emitter this receiver does not hold are dropped (counted).
        c.pt_emits_dropped += payloads
            .particle_emits
            .iter()
            .filter(|x| !now.contains(&x.particles))
            .count() as i64;
        made
    }

    fn free_shader(&mut self, id: Id, ops: &mut OpBuf, c: &mut Counters) {
        self.invalidate_process_variants(id, ops, c);
        let s = self.shaders.remove(&id).unwrap();
        ops.op(Op::FreeRid, 1);
        ops.rid(RidRef::Shader(s.handle));
        self.freed_by_apply += 1;
        c.shaders_freed += 1;
    }

    fn free_process_variant(&mut self, key: &ProcessVariantKey, ops: &mut OpBuf, c: &mut Counters) {
        let variant = self.process_variants.remove(key).unwrap();
        ops.op(Op::FreeRid, 1);
        ops.rid(RidRef::Shader(variant.handle));
        self.freed_by_apply += 1;
        c.shaders_freed += 1;
        c.process_variants_freed += 1;
        c.process_variants_resident -= 1;
    }

    fn invalidate_process_variants(&mut self, shader: Id, ops: &mut OpBuf, c: &mut Counters) {
        let keys: Vec<_> = self
            .process_variants
            .keys()
            .filter(|k| k.0 == shader)
            .cloned()
            .collect();
        for key in keys {
            self.free_process_variant(&key, ops, c);
        }
        for material in self.materials.values_mut() {
            if material
                .process_variant
                .as_ref()
                .is_some_and(|k| k.0 == shader)
            {
                material.process_variant = None;
            }
        }
    }

    fn process_variant(
        &mut self,
        st: &ResolvedState,
        material: Id,
        shader: Id,
        params: &[Param],
        ops: &mut OpBuf,
        c: &mut Counters,
    ) -> Option<u32> {
        if !self.gl_compatibility || self.sab.no_process_variants {
            return None;
        }
        let entry = self.shaders.get(&shader)?;
        let code = entry.process_code.as_deref()?;
        if let Some(key) = self.materials[&material].process_variant.as_ref() {
            if key.0 == shader
                && process_switch_values_match(&entry.process_switches, params, &key.1)
            {
                return Some(self.process_variants[key].handle);
            }
        }
        let values = process_switch_values_from_decls(&entry.process_switches, params);
        let key = (shader, values);
        if !self.process_variants.contains_key(&key) {
            let folded = fold_process_switches_from_decls(code, &entry.process_switches, &key.1)?;
            let handle = self.handle(4);
            ops.op(Op::ShaderCreate, 1);
            ops.u(handle);
            ops.op(Op::ShaderSetCode, 1);
            ops.rid(RidRef::Shader(handle));
            ops.bytes(folded.as_bytes());
            for d in &st.shaders[&shader].default_textures {
                let (rid, _) = self.texture_rid(st, d.tex);
                ops.op(Op::ShaderSetDefaultTexture, 1);
                ops.rid(RidRef::Shader(handle));
                ops.bytes(d.name.as_bytes());
                ops.rid(rid);
                ops.i64(d.index);
                c.default_texture_sets += 1;
            }
            self.process_variants
                .insert(key.clone(), ProcessVariantM { handle, refs: 0 });
            self.created_rids += 1;
            c.shaders_created += 1;
            c.shader_code_sets += 1;
            c.process_variants_created += 1;
            c.process_variants_resident += 1;
        }
        self.release_process_variant(material);
        let variant = self.process_variants.get_mut(&key).unwrap();
        variant.refs += 1;
        let handle = variant.handle;
        self.materials.get_mut(&material).unwrap().process_variant = Some(key);
        Some(handle)
    }

    fn release_process_variant(&mut self, material: Id) {
        if let Some(key) = self
            .materials
            .get_mut(&material)
            .unwrap()
            .process_variant
            .take()
        {
            self.process_variants.get_mut(&key).unwrap().refs -= 1;
        }
    }

    #[allow(clippy::too_many_arguments)]
    fn apply_shaders(
        &mut self,
        st: &ResolvedState,
        payloads: &Payloads,
        prepared: &Prepared,
        ops: &mut OpBuf,
        c: &mut Counters,
        skipped: &mut Vec<SkippedShader>,
        touched: &Touched,
        named: &BTreeSet<Id>,
    ) {
        let free: Vec<Id> = if self.full_scan {
            self.shaders.keys().copied().collect()
        } else {
            touched
                .shaders
                .iter()
                .copied()
                .filter(|id| self.shaders.contains_key(id))
                .collect()
        };
        for id in free {
            let gone = st
                .shaders
                .get(&id)
                .is_none_or(|e| e.status != EntryStatus::Ok);
            if gone {
                self.free_shader(id, ops, c);
            }
        }
        for &id in named {
            let e = &st.shaders[&id];
            let hash = e.hash;
            let current = self.shaders.get(&id).is_some_and(|s| s.hash == hash);
            let mut code: &str = "";
            if !current && e.source == Some(ShaderSource::Payload) {
                code = prepared.shaders[&id];
            } else if !current && e.source == Some(ShaderSource::Withheld) {
                let key = hash.map(|h| h.to_hex()).unwrap_or_default();
                match payloads.library.get(&key) {
                    Some(Library::Ok(text)) => code = text.as_str(),
                    other => {
                        let detail = match other {
                            Some(Library::Missing(d)) => d.clone(),
                            _ => "the library result was not provided before apply".into(),
                        };
                        skipped.push(SkippedShader {
                            id,
                            hash: key,
                            reason: "shader-withheld",
                            detail,
                        });
                        if self.shaders.contains_key(&id) {
                            self.free_shader(id, ops, c);
                        }
                        continue;
                    }
                }
            }
            // FOG-T: the synthetic process-shader placeholder (an engine whose ParticleProcessMaterial
            // assigns its shader outside `get_rid()`); the GL receiver cannot reconstruct the RD-only
            // process shader from its empty `process()`, so emitters that name it are not drawn.
            if !current {
                if code.contains("// Synthetic") {
                    self.synthetic_shaders.insert(id);
                } else {
                    self.synthetic_shaders.remove(&id);
                }
            }
            if !self.shaders.contains_key(&id) {
                let h = self.handle(4);
                ops.op(Op::ShaderCreate, 1);
                ops.u(h);
                self.created_rids += 1;
                self.shaders.insert(
                    id,
                    ShaderM {
                        handle: h,
                        hash: None,
                        defaults: vec![],
                        process_code: None,
                        process_switches: vec![],
                    },
                );
                c.shaders_created += 1;
            }
            let h = self.shaders[&id].handle;
            if self.shaders[&id].hash != hash {
                self.invalidate_process_variants(id, ops, c);
                ops.op(Op::ShaderSetCode, 1);
                ops.rid(RidRef::Shader(h));
                // P3-TM: a shader whose code reads TIME reads the host's shader time instead,
                // set per transaction as a material parameter (`apply_materials`).
                let timed;
                let code = if e.uses.contains(&ShaderUse::Time) {
                    timed = render_stream_core::apply::programs::host_time(code);
                    timed.as_str()
                } else {
                    code
                };
                // PSE (render-stream-12.md "As built (PSE)"): a RendererRD host's particles code
                // on a gl_compatibility receiver, whose GLES3 declares no `emit_subparticle`.
                let stubbed;
                let code = match (self.gl_compatibility, e.mode) {
                    (true, Some(ShaderMode::Particles)) if !self.sab.no_subparticle_stub => {
                        match render_stream_core::apply::programs::without_subparticles(code) {
                            Some(s) => {
                                stubbed = s;
                                c.shaders_subparticles_stubbed += 1;
                                stubbed.as_str()
                            }
                            None => code,
                        }
                    }
                    _ => code,
                };
                let flattened;
                let code = if self.sab.vertex_flat_varyings {
                    flattened = render_stream_core::apply::programs::flat_varyings(code);
                    flattened.as_str()
                } else {
                    code
                };
                let switches = if self.gl_compatibility && e.mode == Some(ShaderMode::Particles) {
                    process_switch_decls(code).unwrap_or_default()
                } else {
                    vec![]
                };
                let entry = self.shaders.get_mut(&id).unwrap();
                entry.process_code = (!switches.is_empty()).then(|| code.to_owned());
                entry.process_switches = switches;
                ops.bytes(code.as_bytes());
                self.shaders.get_mut(&id).unwrap().hash = hash;
                c.shader_code_sets += 1;
            }
            let mut wanted: BTreeSet<String> = BTreeSet::new();
            for d in &e.default_textures {
                let key = format!("{}/{}", d.name, d.index);
                wanted.insert(key.clone());
                let (rid, serial) = self.texture_rid(st, d.tex);
                let sh = self.shaders.get_mut(&id).unwrap();
                if let Some(entry) = sh.defaults.iter_mut().find(|x| x.0 == key) {
                    if entry.3 == serial {
                        continue;
                    }
                    entry.3 = serial;
                } else {
                    sh.defaults.push((key, d.name.clone(), d.index, serial));
                }
                ops.op(Op::ShaderSetDefaultTexture, 1);
                ops.rid(RidRef::Shader(h));
                ops.bytes(d.name.as_bytes());
                ops.rid(rid);
                ops.i64(d.index);
                c.default_texture_sets += 1;
                self.set_process_default_texture(id, &d.name, d.index, rid, ops, c);
            }
            let stale: Vec<(Box<str>, i64)> = self.shaders[&id]
                .defaults
                .iter()
                .filter(|x| !wanted.contains(&x.0))
                .map(|x| (x.1.clone(), x.2))
                .collect();
            for (name, index) in stale {
                ops.op(Op::ShaderSetDefaultTexture, 1);
                ops.rid(RidRef::Shader(h));
                ops.bytes(name.as_bytes());
                ops.rid(RidRef::None);
                ops.i64(index);
                let sh = self.shaders.get_mut(&id).unwrap();
                sh.defaults.retain(|x| !(x.1 == name && x.2 == index));
                c.default_texture_sets += 1;
                self.set_process_default_texture(id, &name, index, RidRef::None, ops, c);
            }
        }
    }

    fn set_process_default_texture(
        &self,
        shader: Id,
        name: &str,
        index: i64,
        rid: RidRef,
        ops: &mut OpBuf,
        c: &mut Counters,
    ) {
        for (key, variant) in &self.process_variants {
            if key.0 == shader {
                ops.op(Op::ShaderSetDefaultTexture, 1);
                ops.rid(RidRef::Shader(variant.handle));
                ops.bytes(name.as_bytes());
                ops.rid(rid);
                ops.i64(index);
                c.default_texture_sets += 1;
            }
        }
    }

    /// MRA: the named materials `apply_materials` visits: all of them under `full_scan` (the walk
    /// before MRA, the oracle), else only those that can send a call ([`MatWalk`]), ascending.
    fn material_visits(
        &mut self,
        st: &ResolvedState,
        named: &BTreeSet<Id>,
        touched: &Touched,
        shaders_moved: &BTreeSet<Id>,
        tex_rid_changed: bool,
    ) -> Vec<Id> {
        let flags = (self.gl_compatibility, self.host_linear_colors, self.sab);
        let w = &mut self.mat_walk;
        let flags_moved = w.flags != Some(flags);
        w.flags = Some(flags);
        if self.full_scan || flags_moved {
            return named.iter().copied().collect();
        }
        let mut v: BTreeSet<Id> = named.difference(&w.prev_named).copied().collect();
        v.extend(touched.materials.iter().filter(|id| named.contains(id)));
        v.extend(w.always.iter().filter(|id| named.contains(id)));
        if !shaders_moved.is_empty() {
            v.extend(named.iter().filter(|id| {
                st.materials
                    .get(id)
                    .and_then(|m| m.shader)
                    .is_some_and(|s| shaders_moved.contains(&s))
            }));
        }
        if tex_rid_changed || !touched.textures.is_empty() {
            for (id, texs) in &w.rid_texs {
                if named.contains(id)
                    && (tex_rid_changed || texs.iter().any(|t| touched.textures.contains(t)))
                {
                    v.insert(*id);
                }
            }
        }
        if self.mra_skip_changed {
            let drop = touched
                .materials
                .iter()
                .find(|id| v.contains(id) && self.materials.contains_key(id))
                .copied();
            if let Some(id) = drop {
                v.remove(&id);
            }
        }
        v.into_iter().collect()
    }

    #[allow(clippy::too_many_arguments)]
    fn apply_materials(
        &mut self,
        st: &ResolvedState,
        ops: &mut OpBuf,
        c: &mut Counters,
        named: &BTreeSet<Id>,
        rid_changed: &mut BTreeSet<Id>,
        touched: &Touched,
        shaders_moved: &BTreeSet<Id>,
        tex_rid_changed: bool,
    ) {
        if self.policy.shader_time == render_stream_core::apply::ShaderTime::Pinned
            && self.pinned_shader_time.is_none()
        {
            self.pinned_shader_time = st.shader_time;
        }
        // An entry changes only through the applied transactions' upserts and removals.
        let resident: Vec<Id> = if self.full_scan {
            self.materials.keys().copied().collect()
        } else {
            touched
                .materials
                .iter()
                .copied()
                .filter(|id| self.materials.contains_key(id))
                .collect()
        };
        for id in resident {
            let gone = st
                .materials
                .get(&id)
                .is_none_or(|e| e.status != EntryStatus::Ok);
            if !gone {
                continue;
            }
            self.release_process_variant(id);
            let m = self.materials.remove(&id).unwrap();
            ops.op(Op::FreeRid, 1);
            ops.rid(RidRef::Material(m.handle));
            self.freed_by_apply += 1;
            c.materials_freed += 1;
            rid_changed.insert(id);
            self.mat_walk.always.remove(&id);
            self.mat_walk.rid_texs.remove(&id);
        }
        let visits = self.material_visits(st, named, touched, shaders_moved, tex_rid_changed);
        if self.mat_walk.prev_named != *named {
            self.mat_walk.prev_named = named.clone();
        }
        for id in visits {
            let e = &st.materials[&id];
            let is_new = !self.materials.contains_key(&id);
            if is_new {
                let h = self.handle(5);
                ops.op(Op::MaterialCreate, 1);
                ops.u(h);
                self.created_rids += 1;
                self.materials.insert(
                    id,
                    MaterialM {
                        handle: h,
                        shader: None,
                        params: vec![],
                        process_variant: None,
                    },
                );
                c.materials_created += 1;
                rid_changed.insert(id);
            }
            let h = self.materials[&id].handle;
            let variant = e
                .shader
                .and_then(|s| self.process_variant(st, id, s, &e.params, ops, c));
            if variant.is_none() {
                self.release_process_variant(id);
            }
            let shader = variant.or_else(|| {
                e.shader
                    .and_then(|s| self.shaders.get(&s))
                    .map(|s| s.handle)
            });
            if shader != self.materials[&id].shader {
                ops.op(Op::MaterialSetShader, 1);
                ops.rid(RidRef::Material(h));
                ops.rid(shader.map(RidRef::Shader).unwrap_or(RidRef::None));
                self.materials.get_mut(&id).unwrap().shader = shader;
                c.material_shader_sets += 1;
            }
            if self.sab.stale_param && !is_new {
                continue;
            }
            let mut wanted: BTreeSet<&str> = BTreeSet::new();
            // PFB: a RendererRD host's particles shader read its colour uniforms linearized.
            let linear = self.gl_compatibility
                && self.host_linear_colors
                && !self.sab.gl_particle_colors
                && e
                    .shader
                    .and_then(|s| st.shaders.get(&s))
                    .is_some_and(|s| s.mode == Some(ShaderMode::Particles));
            for (i, p) in e.params.iter().enumerate() {
                wanted.insert(&p.name);
                if self.materials[&id]
                    .process_variant
                    .as_ref()
                    .is_some_and(|key| key.1.iter().any(|(name, _)| name == &*p.name))
                {
                    // Godot retains material parameters across shader rebinds. Clear any value
                    // we sent before folding, so it cannot override a later shader's default.
                    if self.materials[&id].params.iter().any(|x| x.0 == p.name) {
                        ops.op(Op::MaterialSetParam, 1);
                        ops.rid(RidRef::Material(h));
                        ops.bytes(p.name.as_bytes());
                        ops.bytes(&[crate::vt::T_NIL]);
                        c.param_sets += 1;
                    }
                    self.materials
                        .get_mut(&id)
                        .unwrap()
                        .params
                        .retain(|x| x.0 != p.name);
                    continue;
                }
                let converted;
                let p = match &p.value {
                    ParamValue::Flat(v) if linear && p.ty == VariantType::Color => {
                        converted = Param {
                            name: p.name.clone(),
                            ty: p.ty,
                            value: ParamValue::Flat(
                                render_stream_core::apply::particles::host_uniform_value(
                                    p.ty, v, true,
                                ),
                            ),
                        };
                        &converted
                    }
                    _ => p,
                };
                let m = &self.materials[&id];
                // Held names usually follow the entry order; folded switches can shift them.
                let at = if m.params.get(i).is_some_and(|x| x.0 == p.name) {
                    Some(i)
                } else {
                    m.params.iter().position(|x| x.0 == p.name)
                };
                if at.is_some_and(|at| self.param_matches(st, p, &m.params[at].1)) {
                    continue;
                }
                let (variant, key) = self.param(st, p);
                let m = self.materials.get_mut(&id).unwrap();
                if let Some(at) = at {
                    let entry = &mut m.params[at];
                    if entry.1 == key {
                        continue;
                    }
                    entry.1 = key;
                } else {
                    m.params.push((p.name.clone(), key));
                }
                ops.op(Op::MaterialSetParam, 1);
                ops.rid(RidRef::Material(h));
                ops.bytes(p.name.as_bytes());
                ops.bytes(&variant.out);
                c.param_sets += 1;
                if linear && p.ty == VariantType::Color {
                    c.particle_colors_linearized += 1;
                }
            }
            // P3-TM: the host's shader time, for a material whose shader reads TIME (its code was
            // rewritten to read this parameter, `apply_shaders`).
            let timed = e
                .shader
                .and_then(|s| st.shaders.get(&s))
                .is_some_and(|sh| sh.status == EntryStatus::Ok && sh.uses.contains(&ShaderUse::Time));
            if timed {
                let name = render_stream_core::apply::programs::HOST_TIME_PARAM;
                wanted.insert(name);
                let t = render_stream_core::apply::time::shader_time_policy(
                    st.shader_time,
                    self.policy.shader_time,
                    self.pinned_shader_time,
                    self.sab.shader_time_frozen,
                );
                let key = ParamKey::Val(VariantType::Float, ParamBits::Nums(vec![t.to_bits()], 0));
                let m = self.materials.get_mut(&id).unwrap();
                let send = match m.params.iter_mut().find(|x| &*x.0 == name) {
                    Some(entry) if entry.1 == key => false,
                    Some(entry) => {
                        entry.1 = key;
                        true
                    }
                    None => {
                        m.params.push((name.into(), key));
                        true
                    }
                };
                if send {
                    let mut v = Vt::new();
                    v.float(t);
                    ops.op(Op::MaterialSetParam, 1);
                    ops.rid(RidRef::Material(h));
                    ops.bytes(name.as_bytes());
                    ops.bytes(&v.out);
                    c.param_sets += 1;
                }
            }
            // MRA: what decides whether a later apply must visit this material again.
            if timed || wanted.len() < e.params.len() {
                self.mat_walk.always.insert(id);
            } else {
                self.mat_walk.always.remove(&id);
            }
            let texs: Vec<Id> = e
                .params
                .iter()
                .filter(|p| p.ty == VariantType::Rid)
                .filter_map(|p| match p.value {
                    ParamValue::Tex(t) => Some(t),
                    _ => None,
                })
                .collect();
            if e.params.iter().any(|p| p.ty == VariantType::Rid) {
                self.mat_walk.rid_texs.insert(id, texs);
            } else {
                self.mat_walk.rid_texs.remove(&id);
            }
            let stale: Vec<Box<str>> = self.materials[&id]
                .params
                .iter()
                .filter(|x| !wanted.contains(&*x.0))
                .map(|x| x.0.clone())
                .collect();
            for name in stale {
                ops.op(Op::MaterialSetParam, 1);
                ops.rid(RidRef::Material(h));
                ops.bytes(name.as_bytes());
                ops.bytes(&[crate::vt::T_NIL]);
                c.param_sets += 1;
                self.materials
                    .get_mut(&id)
                    .unwrap()
                    .params
                    .retain(|x| x.0 != name);
            }
        }
        // Sweep after every material rebind so two materials exchanging vectors share the
        // existing shaders, rather than freeing and recreating one midway through the walk.
        let unused: Vec<_> = self
            .process_variants
            .iter()
            .filter(|(_, v)| v.refs == 0)
            .map(|(k, _)| k.clone())
            .collect();
        for key in unused {
            self.free_process_variant(&key, ops, c);
        }
    }

    // One applier step over the resolved state and the run's sinks: grouping them would only add a
    // per-item struct on the hot path.
    #[allow(clippy::too_many_arguments)]
    fn apply_item(
        &mut self,
        st: &ResolvedState,
        id: Id,
        is_new: bool,
        force_content: bool,
        ops: &mut OpBuf,
        c: &mut Counters,
        unsupported: &mut Vec<UnsupportedCommand>,
    ) {
        let wire = &st.items[&id];
        let sab = self.sab;
        let v5 = self.version >= 5;
        let visible = wire.visible && !self.skip_readers.as_ref().is_some_and(|s| s.hidden.contains_key(&id));
        let me = self.items.get_mut(&id).unwrap();
        let rid = RidRef::Item(me.handle);
        if is_new || !feq(&wire.xform, &me.xform) {
            ops.op(Op::ItemSetTransform, 1);
            ops.rid(rid);
            ops.fs(&wire.xform);
            me.xform = wire.xform;
        }
        if is_new || !feq(&wire.modulate, &me.modulate) {
            ops.op(Op::ItemSetModulate, 1);
            ops.rid(rid);
            ops.fs(&wire.modulate);
            me.modulate = wire.modulate;
        }
        if is_new || !feq(&wire.self_modulate, &me.self_modulate) {
            ops.op(Op::ItemSetSelfModulate, 1);
            ops.rid(rid);
            ops.fs(&wire.self_modulate);
            me.self_modulate = wire.self_modulate;
        }
        if is_new || visible != me.visible {
            ops.op(Op::ItemSetVisible, 1);
            ops.rid(rid);
            ops.b(visible);
            me.visible = visible;
        }
        let apply_clip = |me: &mut ItemM, ops: &mut OpBuf| {
            if is_new || wire.clip != me.clip {
                ops.op(Op::ItemSetClip, 1);
                ops.rid(rid);
                ops.b(if sab.ignore_clip { false } else { wire.clip });
                me.clip = wire.clip;
            }
        };
        if sab.clip_before_clear {
            apply_clip(me, ops);
        }
        if is_new
            || wire.custom_rect != me.custom_rect
            || !feq(&wire.custom_rect_rect, &me.custom_rect_floats)
        {
            ops.op(Op::ItemSetCustomRect, 1);
            ops.rid(rid);
            ops.b(wire.custom_rect);
            ops.fs(&wire.custom_rect_rect);
            me.custom_rect = wire.custom_rect;
            me.custom_rect_floats = wire.custom_rect_rect;
        }
        let layer = wire.visibility_layer as i64;
        if is_new || layer != me.visibility_layer {
            ops.op(Op::ItemSetVisibilityLayer, 1);
            ops.rid(rid);
            ops.i64(layer);
            me.visibility_layer = layer;
        }
        if is_new || wire.z_index != me.z_index {
            ops.op(Op::ItemSetZIndex, 1);
            ops.rid(rid);
            ops.i64(wire.z_index);
            me.z_index = wire.z_index;
        }
        if is_new || wire.z_relative != me.z_relative {
            ops.op(Op::ItemSetZRelative, 1);
            ops.rid(rid);
            ops.b(wire.z_relative);
            me.z_relative = wire.z_relative;
        }
        if is_new || wire.behind != me.behind {
            ops.op(Op::ItemSetDrawBehindParent, 1);
            ops.rid(rid);
            ops.b(wire.behind);
            me.behind = wire.behind;
        }
        if is_new || wire.draw_index != me.draw_index {
            ops.op(Op::ItemSetDrawIndex, 1);
            ops.rid(rid);
            ops.i64(wire.draw_index);
            me.draw_index = wire.draw_index;
        }
        if wire.texture_filter != me.texture_filter {
            ops.op(Op::ItemSetDefaultFilter, 1);
            ops.rid(rid);
            ops.u(filter_index(wire.texture_filter));
            me.texture_filter = wire.texture_filter;
        }
        if wire.texture_repeat != me.texture_repeat {
            ops.op(Op::ItemSetDefaultRepeat, 1);
            ops.rid(rid);
            ops.u(repeat_index(wire.texture_repeat));
            me.texture_repeat = wire.texture_repeat;
        }
        if v5 {
            // _apply_item_material
            let mut material_rid: Option<u32> = None;
            let mut reason = "";
            if let Some(m) = wire.material {
                if let Some(mm) = self.materials.get(&m) {
                    material_rid = Some(mm.handle);
                } else if st.materials.contains_key(&m) {
                    reason = "unsupported-material";
                } else {
                    reason = "unknown-material";
                }
            }
            let instance: Vec<(Vt, ParamKey)> = wire
                .instance_params
                .iter()
                .map(|p| self.param(st, p))
                .collect();
            let me = self.items.get_mut(&id).unwrap();
            let wire_changed = wire.material != me.material_wire;
            if !reason.is_empty() && wire_changed {
                unsupported.push(UnsupportedCommand {
                    item: id,
                    name: "canvas_item_set_material".into(),
                    reason,
                });
            }
            me.material_wire = wire.material;
            if material_rid != me.material_rid {
                if !sab.ignore_material {
                    ops.op(Op::ItemSetMaterial, 1);
                    ops.rid(rid);
                    ops.rid(material_rid.map(RidRef::Material).unwrap_or(RidRef::None));
                    c.material_sets += 1;
                }
                me.material_rid = material_rid;
            }
            if wire.use_parent_material != me.use_parent_material {
                ops.op(Op::ItemSetUseParentMaterial, 1);
                ops.rid(rid);
                ops.b(wire.use_parent_material);
                me.use_parent_material = wire.use_parent_material;
                c.use_parent_material_sets += 1;
            }
            let mut wanted: BTreeSet<&str> = BTreeSet::new();
            for (p, (variant, key)) in wire.instance_params.iter().zip(instance) {
                wanted.insert(&p.name);
                if let Some(entry) = me.instance_params.iter_mut().find(|x| x.0 == p.name) {
                    if entry.1 == key {
                        continue;
                    }
                    entry.1 = key;
                } else {
                    me.instance_params.push((p.name.clone(), key));
                }
                ops.op(Op::ItemSetInstanceParam, 1);
                ops.rid(rid);
                ops.bytes(p.name.as_bytes());
                ops.bytes(&variant.out);
                c.instance_param_sets += 1;
            }
            let stale: Vec<Box<str>> = me
                .instance_params
                .iter()
                .filter(|x| !wanted.contains(&*x.0))
                .map(|x| x.0.clone())
                .collect();
            for name in stale {
                ops.op(Op::ItemSetInstanceParam, 1);
                ops.rid(rid);
                ops.bytes(name.as_bytes());
                ops.bytes(&[crate::vt::T_NIL]);
                me.instance_params.retain(|x| x.0 != name);
                c.instance_param_sets += 1;
            }
        }

        // CG1 (render-stream-10.md "Receivers"): re-issue the item's back-buffer state whenever it
        // differs from what this receiver last set; its own Godot does the rest.
        let v10 = self.version >= 10;
        let me = self.items.get_mut(&id).unwrap();
        let group = if v10 && !sab.drop_canvas_group {
            wire.canvas_group
        } else {
            None
        };
        if !canvas_group_eq(&group, &me.canvas_group) {
            // RS's defaults for a disabled call (the engine frees the state, the rest is unused).
            let (mode, clear_margin, fit_empty, fit_margin, blur_mipmaps) = match &group {
                Some(g) => (
                    g.mode_value(),
                    g.clear_margin,
                    g.fit_empty,
                    g.fit_margin,
                    g.blur_mipmaps,
                ),
                None => (0, 5.0, false, 0.0, false),
            };
            ops.op(Op::ItemSetCanvasGroupMode, 1);
            ops.rid(rid);
            ops.i64(mode);
            ops.f(clear_margin);
            ops.b(fit_empty);
            ops.f(fit_margin);
            ops.b(blur_mipmaps);
            me.canvas_group = group;
            c.canvas_group_sets += 1;
        }
        let mut copy = if v10 {
            wire.copy_to_backbuffer.map(|r| {
                if sab.full_backbuffer_copy {
                    [0.0; 4]
                } else {
                    r
                }
            })
        } else {
            None
        };
        // P3-ST's `screen-copy-per-reader` sabotage: a full-target copy on each item whose own
        // material reads the screen, only where the wire sets no copy of its own.
        if sab.screen_copy_per_reader && v5 && copy.is_none() {
            let reads_screen = wire
                .material
                .and_then(|m| st.materials.get(&m))
                .and_then(|m| m.shader)
                .and_then(|s| st.shaders.get(&s))
                .is_some_and(|s| s.uses.contains(&ShaderUse::ScreenTexture));
            if reads_screen {
                copy = Some([0.0; 4]);
            }
        }
        if !rect_bits_eq(&copy, &me.copy_to_backbuffer) {
            ops.op(Op::ItemSetCopyToBackbuffer, 1);
            ops.rid(rid);
            ops.b(copy.is_some());
            ops.fs(&copy.unwrap_or([0.0; 4]));
            me.copy_to_backbuffer = copy;
            c.backbuffer_copy_sets += 1;
        }

        // UIT (render-stream-11.md "As built (UIT)"): re-issue the item's identity flag whenever it
        // differs from what this receiver last set (a fresh RS item starts false); its own Godot
        // then draws the item with the canvas transform alone, as the host's did.
        let identity = wire.use_identity_transform && !sab.ignore_identity_transform;
        if identity != me.use_identity_transform {
            ops.op(Op::ItemSetUseIdentityTransform, 1);
            ops.rid(rid);
            ops.b(identity);
            me.use_identity_transform = identity;
        }

        // P3-ST: a refused screen reader draws nothing (drawn plain it would cover what it reads).
        let screen_skip = v5 && self.refused_screen_reader(st, id);
        let skip_changed = screen_skip != self.items[&id].screen_skip;
        self.items.get_mut(&id).unwrap().screen_skip = screen_skip;
        let me_version = self.items[&id].content_version;
        if is_new || force_content || skip_changed || wire.content_version != me_version {
            if !is_new {
                ops.op(Op::ItemClear, 1);
                ops.rid(rid);
                if !sab.clip_before_clear {
                    self.items.get_mut(&id).unwrap().clip = false;
                }
            }
            // G8kf: forget the textures the last replay skipped, replay, remember the new ones.
            for tex in std::mem::take(&mut self.items.get_mut(&id).unwrap().skipped_tex) {
                if let Some(set) = self.skipped_items.get_mut(&tex) {
                    set.remove(&id);
                    if set.is_empty() {
                        self.skipped_items.remove(&tex);
                    }
                }
            }
            self.tex_skips.borrow_mut().clear();
            if !screen_skip {
                self.replay(st, id, rid, &wire.commands, ops, c, unsupported);
            }
            let mut skipped: Vec<Id> = std::mem::take(&mut *self.tex_skips.borrow_mut());
            skipped.sort_unstable();
            skipped.dedup();
            for tex in &skipped {
                self.skipped_items.entry(*tex).or_default().insert(id);
            }
            let me = self.items.get_mut(&id).unwrap();
            me.skipped_tex = skipped;
            me.content_version = wire.content_version;
        }
        if !sab.clip_before_clear {
            let me = self.items.get_mut(&id).unwrap();
            apply_clip(me, ops);
        }
    }

    /// P3-ST: whether `id`'s effective material (its own, or an ancestor's while
    /// `use_parent_material` holds) is one this receiver did not create -- refused on the wire --
    /// and its shader reads the screen texture.
    fn refused_screen_reader(&self, st: &ResolvedState, id: Id) -> bool {
        let mut item = &st.items[&id];
        let mut hops = 0;
        while item.use_parent_material && hops < 4096 {
            match item.parent.as_ref() {
                Some(p) if p.kind == ParentKind::Item => match st.items.get(&p.id) {
                    Some(parent) => item = parent,
                    None => break,
                },
                _ => break,
            }
            hops += 1;
        }
        let Some(mid) = item.material else {
            return false;
        };
        let Some(m) = st.materials.get(&mid) else {
            return false;
        };
        let Some((sid, shader)) = m.shader.and_then(|s| st.shaders.get(&s).map(|e| (s, e))) else {
            return false;
        };
        if !shader.uses.contains(&ShaderUse::ScreenTexture) {
            return false;
        }
        // Refused: the material or its shader is unsupported on the wire, or this receiver made
        // no code for it (a withheld shader without the library).
        m.status != EntryStatus::Ok
            || shader.status != EntryStatus::Ok
            || !self.materials.contains_key(&mid)
            || self.shaders.get(&sid).is_none_or(|x| x.hash.is_none())
    }

    #[allow(clippy::too_many_arguments)]
    fn replay(
        &self,
        st: &ResolvedState,
        id: Id,
        rid: RidRef,
        cmds: &Commands,
        ops: &mut OpBuf,
        c: &mut Counters,
        unsupported: &mut Vec<UnsupportedCommand>,
    ) {
        let sab = self.sab;
        for cmd in &cmds.list {
            let op_name = cmd.op();
            match cmd {
                Command::Rect { aa, rect, color } => {
                    ops.op(Op::AddRect, 1);
                    ops.rid(rid);
                    ops.fs(rect);
                    ops.fs(color);
                    ops.b(*aa);
                    c.replayed += 1;
                }
                Command::TextureRect {
                    tex,
                    tile,
                    transpose,
                    rect,
                    modulate,
                } => {
                    let (ok, t, reason) = self.texture_for(st, *tex);
                    if !ok {
                        c.skipped += 1;
                        unsupported.push(UnsupportedCommand {
                            item: id,
                            name: format!("canvas_item_{op_name}"),
                            reason,
                        });
                        continue;
                    }
                    ops.op(Op::AddTextureRect, 1);
                    ops.rid(rid);
                    ops.fs(rect);
                    ops.rid(t);
                    ops.b(*tile);
                    ops.fs(modulate);
                    ops.b(*transpose);
                    c.replayed += 1;
                }
                Command::TextureRectRegion {
                    tex,
                    transpose,
                    clip_uv,
                    rect,
                    src,
                    modulate,
                } => {
                    let (ok, t, reason) = self.texture_for(st, *tex);
                    if !ok {
                        c.skipped += 1;
                        unsupported.push(UnsupportedCommand {
                            item: id,
                            name: format!("canvas_item_{op_name}"),
                            reason,
                        });
                        continue;
                    }
                    ops.op(Op::AddTextureRectRegion, 1);
                    ops.rid(rid);
                    ops.fs(rect);
                    ops.rid(t);
                    ops.fs(src);
                    ops.fs(modulate);
                    ops.b(*transpose);
                    ops.b(*clip_uv);
                    c.replayed += 1;
                }
                Command::MsdfTextureRectRegion {
                    tex,
                    outline,
                    rect,
                    src,
                    modulate,
                    px_range,
                    scale,
                } => {
                    if sab.drop_msdf {
                        continue;
                    }
                    let (ok, t, reason) = self.texture_for(st, *tex);
                    if !ok {
                        c.skipped += 1;
                        unsupported.push(UnsupportedCommand {
                            item: id,
                            name: format!("canvas_item_{op_name}"),
                            reason,
                        });
                        continue;
                    }
                    ops.op(Op::AddMsdfTextureRectRegion, 1);
                    ops.rid(rid);
                    ops.fs(rect);
                    ops.rid(t);
                    ops.fs(src);
                    ops.fs(modulate);
                    ops.i64(*outline);
                    ops.f(*px_range);
                    ops.f(*scale);
                    c.replayed += 1;
                    c.msdf += 1;
                }
                Command::Line { .. }
                | Command::Polyline { .. }
                | Command::Multiline { .. }
                | Command::Circle { .. }
                | Command::Primitive { .. }
                | Command::Polygon { .. }
                | Command::TriangleArray { .. }
                | Command::NinePatch { .. }
                | Command::SetTransform { .. }
                | Command::ClipIgnore { .. } => {
                    if matches!(cmd, Command::SetTransform { .. }) && sab.ignore_set_transform {
                        continue;
                    }
                    if matches!(cmd, Command::ClipIgnore { .. }) && sab.ignore_clip_ignore {
                        continue;
                    }
                    let mut geometry_tex = RidRef::None;
                    let textured = matches!(
                        cmd,
                        Command::Primitive { .. }
                            | Command::Polygon { .. }
                            | Command::TriangleArray { .. }
                            | Command::NinePatch { .. }
                    );
                    if textured {
                        let (ok, t, reason) = self.texture_for(st, cmd.tex());
                        if !ok {
                            c.skipped += 1;
                            unsupported.push(UnsupportedCommand {
                                item: id,
                                name: format!("canvas_item_{op_name}"),
                                reason,
                            });
                            continue;
                        }
                        geometry_tex = t;
                    }
                    replay_geometry(ops, rid, cmd, cmds, geometry_tex, sab);
                    c.replayed += 1;
                    c.geometry += 1;
                }
                Command::Mesh {
                    mesh,
                    tex,
                    transform,
                    modulate,
                } => {
                    let reason = match st.meshes.get(mesh) {
                        None => "unknown-mesh",
                        Some(m) if m.status == EntryStatus::Freed => "mesh-freed",
                        Some(m) if m.status != EntryStatus::Ok => "unsupported-mesh",
                        Some(_) if !self.meshes.contains_key(mesh) => "mesh-not-resident",
                        Some(_) => "",
                    };
                    if !reason.is_empty() {
                        c.skipped_mesh += 1;
                        unsupported.push(UnsupportedCommand {
                            item: id,
                            name: "canvas_item_add_mesh".into(),
                            reason,
                        });
                        continue;
                    }
                    let (ok, t, reason) = self.texture_for(st, *tex);
                    if !ok {
                        c.skipped += 1;
                        unsupported.push(UnsupportedCommand {
                            item: id,
                            name: "canvas_item_add_mesh".into(),
                            reason,
                        });
                        continue;
                    }
                    ops.op(Op::AddMesh, 1);
                    ops.rid(rid);
                    ops.rid(RidRef::Mesh(self.meshes[mesh].handle));
                    ops.fs(transform);
                    ops.fs(modulate);
                    ops.rid(t);
                    c.replayed += 1;
                    c.mesh_commands += 1;
                }
                Command::Unsupported { name, reason } => {
                    c.skipped += 1;
                    unsupported.push(UnsupportedCommand {
                        item: id,
                        name: name.to_string(),
                        reason: reason.as_str(),
                    });
                }
                // /12: PM6a draws a resident emitter. The `undrawn-particles` sabotage is the
                // pre-PM6 planner (PM5): typed, counted, not drawn.
                Command::Particles { particles, tex } => {
                    if sab.undrawn_particles {
                        c.particles_commands_undrawn += 1;
                        unsupported.push(UnsupportedCommand {
                            item: id,
                            name: "canvas_item_add_particles".into(),
                            reason: "particles-undrawn",
                        });
                        continue;
                    }
                    let reason = match st.particles.get(particles) {
                        None => "unknown-particles",
                        Some(p) if p.status == EntryStatus::Freed => "particles-freed",
                        Some(p) if p.status != EntryStatus::Ok => "unsupported-particles",
                        Some(_) if !self.particles.contains_key(particles) => {
                            "particles-not-resident"
                        }
                        Some(_) => "",
                    };
                    if !reason.is_empty() {
                        c.skipped_particles_commands += 1;
                        unsupported.push(UnsupportedCommand {
                            item: id,
                            name: "canvas_item_add_particles".into(),
                            reason,
                        });
                        continue;
                    }
                    let (ok, t, reason) = self.texture_for(st, *tex);
                    if !ok {
                        c.skipped += 1;
                        unsupported.push(UnsupportedCommand {
                            item: id,
                            name: "canvas_item_add_particles".into(),
                            reason,
                        });
                        continue;
                    }
                    if sab.undrawn_particle_items {
                        continue;
                    }
                    ops.op(Op::AddParticles, 1);
                    ops.rid(rid);
                    ops.rid(RidRef::Particles(self.particles[particles].handle));
                    ops.rid(t);
                    c.replayed += 1;
                    c.particles_commands += 1;
                }
                // /11: PM2 draws a resident multimesh. The `undrawn-multimesh` sabotage is the
                // pre-PM2 planner (PM1): typed, counted, not drawn.
                Command::Multimesh { multimesh, tex } => {
                    if sab.undrawn_multimesh {
                        c.multimesh_commands_undrawn += 1;
                        unsupported.push(UnsupportedCommand {
                            item: id,
                            name: "canvas_item_add_multimesh".into(),
                            reason: "multimesh-undrawn",
                        });
                        continue;
                    }
                    let reason = match st.multimeshes.get(multimesh) {
                        None => "unknown-multimesh",
                        Some(m) if m.status == EntryStatus::Freed => "multimesh-freed",
                        Some(m) if m.status != EntryStatus::Ok => "unsupported-multimesh",
                        Some(_) if !self.multimeshes.contains_key(multimesh) => {
                            "multimesh-not-resident"
                        }
                        Some(_) => "",
                    };
                    if !reason.is_empty() {
                        c.skipped_multimesh_commands += 1;
                        unsupported.push(UnsupportedCommand {
                            item: id,
                            name: "canvas_item_add_multimesh".into(),
                            reason,
                        });
                        continue;
                    }
                    let (ok, t, reason) = self.texture_for(st, *tex);
                    if !ok {
                        c.skipped += 1;
                        unsupported.push(UnsupportedCommand {
                            item: id,
                            name: "canvas_item_add_multimesh".into(),
                            reason,
                        });
                        continue;
                    }
                    ops.op(Op::AddMultimesh, 1);
                    ops.rid(rid);
                    ops.rid(RidRef::Multimesh(self.multimeshes[multimesh].handle));
                    ops.rid(t);
                    c.replayed += 1;
                    c.multimesh_commands += 1;
                }
            }
        }
    }

    /// Invalidate CanvasTexture caches while the channel image's RD uniform sets are still valid.
    /// Replacing or freeing the image implicitly frees those sets; a later CanvasTexture cache
    /// invalidation would otherwise try to free the stale IDs again. Visit only actual bindings.
    fn clear_channel_caches(&self, image: Id, ops: &mut OpBuf) {
        let Some(users) = self.canvas_channel_users.get(&image) else {
            return;
        };
        let image = &self.textures[&image];
        for canvas in users {
            let canvas = &self.textures[canvas];
            ops.op(Op::CanvasTextureSetChannel, 1);
            ops.rid(RidRef::Texture(canvas.handle));
            ops.u(0); // CANVAS_TEXTURE_CHANNEL_DIFFUSE
            ops.rid(RidRef::Texture(image.handle));
        }
    }

    fn remove_channel_user(&mut self, canvas: Id, image: Option<Id>) {
        if let Some(image) = image {
            if let Some(users) = self.canvas_channel_users.get_mut(&image) {
                users.remove(&canvas);
                if users.is_empty() {
                    self.canvas_channel_users.remove(&image);
                }
            }
        }
    }

    /// `dispose()`: frees every RID this planner created (items, owned canvases, textures, meshes,
    /// materials, shaders), puts canvas 1's modulate back to white, forgets all state.
    pub fn dispose(&mut self, ops: &mut OpBuf) -> i64 {
        let mut n = 0i64;
        let ops_before = ops.rs_calls;
        let items = std::mem::take(&mut self.items);
        for m in items.values() {
            ops.op(Op::FreeRid, 1);
            ops.rid(RidRef::Item(m.handle));
            n += 1;
        }
        let canvases = std::mem::take(&mut self.canvases);
        for m in canvases.values() {
            if m.owned {
                ops.op(Op::FreeRid, 1);
                ops.rid(m.rid);
                n += 1;
            }
        }
        let textures = std::mem::take(&mut self.textures);
        // RD CanvasTextures own cached uniform sets that reference their channel images.
        // Release those sets before freeing images, whose RD dependencies free the sets too.
        let ordered_textures = textures
            .values()
            .filter(|m| m.kind == TexKind::Canvas)
            .chain(textures.values().filter(|m| m.kind != TexKind::Canvas));
        for m in ordered_textures {
            ops.op(Op::FreeRid, 1);
            ops.rid(RidRef::Texture(m.handle));
            n += 1;
        }
        // PM6a: emitters before the materials and meshes they name.
        let particles = std::mem::take(&mut self.particles);
        for m in particles.values() {
            ops.op(Op::FreeRid, 1);
            ops.rid(RidRef::Particles(m.handle));
            n += 1;
        }
        // PM2: multimeshes before the meshes they draw.
        let multimeshes = std::mem::take(&mut self.multimeshes);
        for m in multimeshes.values() {
            ops.op(Op::FreeRid, 1);
            ops.rid(RidRef::Multimesh(m.handle));
            n += 1;
        }
        let meshes = std::mem::take(&mut self.meshes);
        for m in meshes.values() {
            ops.op(Op::FreeRid, 1);
            ops.rid(RidRef::Mesh(m.handle));
            n += 1;
        }
        let materials = std::mem::take(&mut self.materials);
        for m in materials.values() {
            ops.op(Op::FreeRid, 1);
            ops.rid(RidRef::Material(m.handle));
            n += 1;
        }
        let shaders = std::mem::take(&mut self.shaders);
        for m in std::mem::take(&mut self.process_variants).values() {
            ops.op(Op::FreeRid, 1);
            ops.rid(RidRef::Shader(m.handle));
            n += 1;
        }
        for m in shaders.values() {
            ops.op(Op::FreeRid, 1);
            ops.rid(RidRef::Shader(m.handle));
            n += 1;
        }
        if !feq(&self.root_modulate, &WHITE) && !self.sab.ignore_canvas_modulate {
            ops.op(Op::CanvasSetModulate, 1);
            ops.rid(RidRef::RootCanvas);
            ops.fs(&WHITE);
        }
        self.root_modulate = WHITE;
        self.root_xform = None;
        self.default_filter = None;
        self.default_repeat = None;
        self.named.clear();
        self.tex_count.clear();
        self.mesh_count.clear();
        self.mat_count.clear();
        self.mat_items.clear();
        self.mm_count.clear();
        self.mm_items.clear();
        self.mm_meshes.clear();
        self.pt_count.clear();
        self.pt_items.clear();
        self.rid_param_items.clear();
        self.mattex.clear();
        self.canvas_ids.clear();
        self.canvas_channel_users.clear();
        self.skipped_items.clear();
        self.tex_skips.borrow_mut().clear();
        self.touched.clear();
        if self.skip_readers.is_some() { self.skip_readers = Some(Box::default()); }
        self.synthetic_shaders.clear();
        self.rs_calls += (ops.rs_calls - ops_before) as i64;
        self.disposed_frees = n;
        n
    }
}

/// `_replay_geometry()`: one /4 immediate-geometry or command-list-state command.
fn replay_geometry(
    ops: &mut OpBuf,
    rid: RidRef,
    cmd: &Command,
    cmds: &Commands,
    tex: RidRef,
    sab: Sabotage,
) {
    match cmd {
        Command::Line {
            aa,
            from,
            to,
            colour,
            width,
        } => {
            ops.op(Op::AddLine, 1);
            ops.rid(rid);
            ops.fs(from);
            ops.fs(to);
            ops.fs(colour);
            ops.f(*width);
            ops.b(*aa);
        }
        Command::Polyline {
            aa,
            width,
            points,
            colors,
        }
        | Command::Multiline {
            aa,
            width,
            points,
            colors,
        } => {
            let op = if matches!(cmd, Command::Polyline { .. }) {
                Op::AddPolyline
            } else {
                Op::AddMultiline
            };
            ops.op(op, 1);
            ops.rid(rid);
            ops.farray(cmds.pairs(*points), 2);
            ops.farray(cmds.quads(*colors), 4);
            ops.f(*width);
            ops.b(*aa);
        }
        Command::Circle {
            aa,
            position,
            radius,
            colour,
        } => {
            ops.op(Op::AddCircle, 1);
            ops.rid(rid);
            ops.fs(position);
            ops.f(*radius);
            ops.fs(colour);
            ops.b(*aa);
        }
        Command::Primitive {
            points,
            colors,
            uvs,
            ..
        }
        | Command::Polygon {
            points,
            colors,
            uvs,
            ..
        } => {
            let op = if matches!(cmd, Command::Primitive { .. }) {
                Op::AddPrimitive
            } else {
                Op::AddPolygon
            };
            ops.op(op, 1);
            ops.rid(rid);
            ops.farray(cmds.pairs(*points), 2);
            ops.farray(cmds.quads(*colors), 4);
            ops.farray(cmds.pairs(*uvs), 2);
            ops.rid(tex);
        }
        Command::TriangleArray {
            count,
            points,
            colors,
            uvs,
            indices,
            ..
        } => {
            ops.op(Op::AddTriangleArray, 1);
            ops.rid(rid);
            ops.iarray(cmds.ints(*indices));
            ops.farray(cmds.pairs(*points), 2);
            ops.farray(cmds.quads(*colors), 4);
            ops.farray(cmds.pairs(*uvs), 2);
            ops.rid(tex);
            ops.i64(*count);
        }
        Command::NinePatch {
            rect,
            source,
            margins,
            x_axis,
            y_axis,
            draw_center,
            modulate,
            ..
        } => {
            let (x, y) = if sab.ignore_nine_patch_axis {
                (Axis::Stretch, Axis::Stretch)
            } else {
                (*x_axis, *y_axis)
            };
            ops.op(Op::AddNinePatch, 1);
            ops.rid(rid);
            ops.fs(rect);
            ops.fs(source);
            ops.rid(tex);
            ops.fs(margins);
            ops.u(axis_index(x));
            ops.u(axis_index(y));
            ops.b(*draw_center);
            ops.fs(modulate);
        }
        Command::SetTransform { transform } => {
            ops.op(Op::AddSetTransform, 1);
            ops.rid(rid);
            ops.fs(transform);
        }
        Command::ClipIgnore { ignore } => {
            ops.op(Op::AddClipIgnore, 1);
            ops.rid(rid);
            ops.b(*ignore);
        }
        _ => unreachable!("not a geometry command"),
    }
}

/// `_param_variant()` for every type but `rid`: the exact Variant the host's engine received.
fn write_param_variant(v: &mut Vt, p: &Param) {
    use VariantType as T;
    let vals: Vec<f64> = match &p.value {
        ParamValue::Nil => {
            v.nil();
            return;
        }
        ParamValue::Tex(_) => {
            v.nil();
            return;
        }
        ParamValue::Scalar(x) => vec![*x],
        ParamValue::Flat(xs) => xs.clone(),
        ParamValue::Nested { values, .. } => values.clone(),
    };
    let ints = |n: usize| -> Vec<i64> { vals.iter().take(n).map(|x| *x as i64).collect() };
    let f = |n: usize| -> Vec<f64> { vals.iter().take(n).copied().collect() };
    match p.ty {
        T::Nil | T::Rid => v.nil(),
        T::Bool => v.bool(vals[0] != 0.0),
        T::Int => v.int(vals[0] as i64),
        T::Float => v.float(vals[0]),
        T::Vector2 => v.math_f(gd::VECTOR2, &f(2)),
        T::Vector2i => v.math_i(gd::VECTOR2I, &ints(2)),
        T::Rect2 => v.math_f(gd::RECT2, &f(4)),
        T::Rect2i => v.math_i(gd::RECT2I, &ints(4)),
        T::Vector3 => v.math_f(gd::VECTOR3, &f(3)),
        T::Vector3i => v.math_i(gd::VECTOR3I, &ints(3)),
        T::Transform2d => v.math_f(gd::TRANSFORM2D, &f(6)),
        T::Vector4 => v.math_f(gd::VECTOR4, &f(4)),
        T::Vector4i => v.math_i(gd::VECTOR4I, &ints(4)),
        T::Plane => v.math_f(gd::PLANE, &f(4)),
        T::Quaternion => v.math_f(gd::QUATERNION, &f(4)),
        T::Aabb => v.math_f(gd::AABB, &f(6)),
        T::Basis => v.math_f(gd::BASIS, &f(9)),
        T::Transform3d => v.math_f(gd::TRANSFORM3D, &f(12)),
        T::Projection => v.math_f(gd::PROJECTION, &f(16)),
        T::Color => v.math_f(gd::COLOR, &f(4)),
        T::PackedInt32Array => {
            let xs: Vec<i64> = vals.iter().map(|x| *x as i64).collect();
            v.packed_i(gd::PACKED_INT32_ARRAY, &xs)
        }
        T::PackedInt64Array => {
            let xs: Vec<i64> = vals.iter().map(|x| *x as i64).collect();
            v.packed_i(gd::PACKED_INT64_ARRAY, &xs)
        }
        T::PackedFloat32Array => v.packed_f(gd::PACKED_FLOAT32_ARRAY, vals.len(), &vals),
        T::PackedFloat64Array => v.packed_f(gd::PACKED_FLOAT64_ARRAY, vals.len(), &vals),
        T::PackedVector2Array => v.packed_f(gd::PACKED_VECTOR2_ARRAY, vals.len() / 2, &vals),
        T::PackedVector3Array => v.packed_f(gd::PACKED_VECTOR3_ARRAY, vals.len() / 3, &vals),
        T::PackedVector4Array => v.packed_f(gd::PACKED_VECTOR4_ARRAY, vals.len() / 4, &vals),
        T::PackedColorArray => v.packed_f(gd::PACKED_COLOR_ARRAY, vals.len() / 4, &vals),
    }
}

fn int_dict(v: &mut Vt, entries: &[(&str, i64)]) {
    v.dict(entries.len());
    for (k, x) in entries {
        v.key(k);
        v.int(*x);
    }
}

/// apply_state()'s return Dictionary, in its key order. `item_calls` and `param_calls` (test
/// instrumentation of rs_applier.gd) are empty here.
// The stats Dictionary's inputs, one per counter group, written in its key order.
#[allow(clippy::too_many_arguments)]
fn write_stats(
    v: &mut Vt,
    c: &Counters,
    rs_calls: i64,
    unsupported: &[UnsupportedCommand],
    uploads: &[Upload],
    mesh_uploads: &MeshUploadRows,
    skipped: &[SkippedShader],
    summary_uploads: bool,
) {
    // PM1: `multimesh_commands_undrawn` is a key only when non-zero; PM2: so is
    // `multimesh_resources` (only when one of its counters is).
    let mm_resources = [
        ("multimeshes_created", c.mm_created),
        ("multimeshes_freed", c.mm_freed),
        ("allocations", c.mm_allocations),
        ("mesh_sets", c.mm_mesh_sets),
        ("custom_aabb_sets", c.mm_aabb_sets),
        ("visible_sets", c.mm_visible_sets),
        ("buffer_sets", c.mm_buffer_sets),
        ("buffer_bytes", c.mm_buffer_bytes),
        ("multimesh_commands", c.multimesh_commands),
        ("skipped_multimesh_commands", c.skipped_multimesh_commands),
    ];
    let mm_any = mm_resources.iter().any(|(_, n)| *n != 0);
    // PM6a: `particles_resources`, only when one of its counters is non-zero.
    let mut pt_resources = vec![
        ("particles_created", c.pt_created),
        ("particles_freed", c.pt_freed),
        ("setters", c.pt_setters),
        ("seed_sets", c.pt_seed_sets),
        ("material_sets", c.pt_material_sets),
        ("draw_pass_sets", c.pt_draw_pass_sets),
        ("subemitter_sets", c.pt_subemitter_sets),
        ("restarts", c.pt_restarts),
        ("process_requests", c.pt_process_requests),
        ("emits", c.pt_emits),
        ("emits_dropped", c.pt_emits_dropped),
        ("particles_commands", c.particles_commands),
        ("skipped_particles_commands", c.skipped_particles_commands),
    ];
    if c.pt_trails_skipped > 0 {
        pt_resources.push(("trails_skipped", c.pt_trails_skipped));
    }
    // FOG-T: only when an emitter was skipped, so every other stream's stats are unchanged.
    if c.pt_synthetic_skipped > 0 {
        pt_resources.push(("synthetic_skipped", c.pt_synthetic_skipped));
    }
    // PFB: only when a colour was linearized, so every other stream's stats are unchanged.
    if c.particle_colors_linearized > 0 {
        pt_resources.push(("colors_linearized", c.particle_colors_linearized));
    }
    // PSE: likewise only when a shader's emit_subparticle calls were stubbed.
    if c.shaders_subparticles_stubbed > 0 {
        pt_resources.push(("shaders_subparticles_stubbed", c.shaders_subparticles_stubbed));
    }
    if c.process_variants_created != 0 || c.process_variants_freed != 0 {
        pt_resources.push(("process_variants_created", c.process_variants_created));
        pt_resources.push(("process_variants_freed", c.process_variants_freed));
        pt_resources.push(("process_variants_resident", c.process_variants_resident));
    }
    let pt_any = pt_resources.iter().any(|(_, n)| *n != 0);
    v.dict(
        18 + (c.multimesh_commands_undrawn > 0) as usize
            + mm_any as usize
            + (c.particles_commands_undrawn > 0) as usize
            + pt_any as usize
            + summary_uploads as usize,
    );
    v.key("created");
    v.int(c.created);
    v.key("freed");
    v.int(c.freed);
    v.key("reparented");
    v.int(c.reparented);
    v.key("commands_replayed");
    v.int(c.replayed);
    v.key("rs_calls");
    v.int(rs_calls);
    v.key("unsupported_commands");
    v.array(unsupported.len());
    for u in unsupported {
        v.dict(3);
        v.key("item");
        v.int(u.item as i64);
        v.key("name");
        v.str(&u.name);
        v.key("reason");
        v.str(u.reason);
    }
    v.key("resources");
    int_dict(
        v,
        &[
            ("created", c.tex_created),
            ("updated", c.tex_updated),
            ("replaced", c.tex_replaced),
            ("freed", c.tex_freed),
            ("upload_bytes", c.upload_bytes),
            ("skipped_commands", c.skipped),
        ],
    );
    v.key("uploads");
    if summary_uploads {
        v.int(uploads.len() as i64);
        v.key("upload_count");
        v.int(uploads.iter().filter(|u| u.op != "placeholder").count() as i64);
    } else {
        v.array(uploads.len());
        for u in uploads {
            v.dict(if u.encoding.is_some() { 5 } else { 4 });
            v.key("id");
            v.int(u.id as i64);
            v.key("hash");
            v.opt_str(u.hash.map(|h| h.to_hex()).as_deref());
            v.key("op");
            v.str(u.op);
            v.key("data_bytes");
            v.int(u.data_bytes);
            if let Some(e) = u.encoding {
                v.key("encoding");
                v.str(e);
            }
        }
    }
    v.key("item_calls");
    v.array(0);
    v.key("msdf_commands");
    v.int(c.msdf);
    v.key("geometry_commands");
    v.int(c.geometry);
    v.key("mesh_commands");
    v.int(c.mesh_commands);
    // /11 (PM1) only in practice: below /11 there is no add_multimesh, and the stats stay
    // byte-identical.
    if c.multimesh_commands_undrawn > 0 {
        v.key("multimesh_commands_undrawn");
        v.int(c.multimesh_commands_undrawn);
    }
    // /12 (PM5) only in practice: below /12 there is no add_particles, and the stats stay
    // byte-identical.
    if c.particles_commands_undrawn > 0 {
        v.key("particles_commands_undrawn");
        v.int(c.particles_commands_undrawn);
    }
    if mm_any {
        v.key("multimesh_resources");
        int_dict(v, &mm_resources);
    }
    if pt_any {
        v.key("particles_resources");
        int_dict(v, &pt_resources);
    }
    v.key("mesh_resources");
    let mut mesh_resources = vec![
        ("meshes_created", c.meshes_created),
        ("meshes_rebuilt", c.meshes_rebuilt),
        ("meshes_freed", c.meshes_freed),
        ("surface_updates", c.surface_updates),
        ("mesh_upload_bytes", c.mesh_upload_bytes),
        ("skipped_mesh_commands", c.skipped_mesh),
    ];
    // /11 only in practice: below /11 no mesh is dynamic, and the stats stay byte-identical.
    if c.meshes_dynamic_undrawn > 0 {
        mesh_resources.push(("meshes_dynamic_undrawn", c.meshes_dynamic_undrawn));
    }
    int_dict(v, &mesh_resources);
    v.key("mesh_uploads");
    if summary_uploads {
        v.int(mesh_uploads.count as i64);
    } else {
        let mesh_uploads = mesh_uploads.rows.as_deref().unwrap_or(&[]);
        v.array(mesh_uploads.len());
        for u in mesh_uploads {
            v.dict(5);
            v.key("id");
            v.int(u.id as i64);
            v.key("op");
            v.str(u.op);
            v.key("surfaces");
            v.array(u.surfaces.len());
            for s in &u.surfaces {
                v.int(*s);
            }
            v.key("buffers");
            v.array(u.buffers.len());
            for b in &u.buffers {
                v.str(b);
            }
            v.key("bytes");
            v.int(u.bytes);
        }
    }
    v.key("material_resources");
    int_dict(
        v,
        &[
            ("shaders_created", c.shaders_created),
            ("shader_code_sets", c.shader_code_sets),
            ("shaders_freed", c.shaders_freed),
            ("default_texture_sets", c.default_texture_sets),
            ("materials_created", c.materials_created),
            ("materials_freed", c.materials_freed),
            ("material_shader_sets", c.material_shader_sets),
            ("param_sets", c.param_sets),
            ("instance_param_sets", c.instance_param_sets),
            ("material_sets", c.material_sets),
            ("use_parent_material_sets", c.use_parent_material_sets),
            ("modulate_sets", c.modulate_sets),
        ],
    );
    v.key("skipped_shaders");
    v.array(skipped.len());
    for s in skipped {
        v.dict(4);
        v.key("id");
        v.int(s.id as i64);
        v.key("hash");
        v.str(&s.hash);
        v.key("reason");
        v.str(s.reason);
        v.key("detail");
        v.str(&s.detail);
    }
    v.key("param_calls");
    v.array(0);
    v.key("canvas_resources");
    int_dict(
        v,
        &[
            ("canvases_created", c.canvases_created),
            ("canvas_attach", c.canvas_attach),
            ("canvas_stacking_sets", c.canvas_stacking_sets),
            ("canvas_group_sets", c.canvas_group_sets),
            ("backbuffer_copy_sets", c.backbuffer_copy_sets),
        ],
    );
}

/// PM6a: `RS::ParticlesMode`, `RS::ParticlesDrawOrder` and `RS::ParticlesTransformAlign` as ints.
fn pt_mode(e: &Particles) -> i64 {
    match e.mode {
        ParticlesMode::D2 => 0,
        ParticlesMode::D3 => 1,
    }
}

fn pt_order(e: &Particles) -> i64 {
    match e.draw_order {
        ParticlesDrawOrder::Index => 0,
        ParticlesDrawOrder::Lifetime => 1,
        ParticlesDrawOrder::ReverseLifetime => 2,
        ParticlesDrawOrder::ViewDepth => 3,
    }
}

fn pt_align(e: &Particles) -> i64 {
    match e.transform_align {
        ParticlesTransformAlign::Disabled => 0,
        ParticlesTransformAlign::ZBillboard => 1,
        ParticlesTransformAlign::YToVelocity => 2,
        ParticlesTransformAlign::ZBillboardYToVelocity => 3,
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    pub(super) fn emitter() -> Particles {
        Particles {
            id: 1,
            origin: Origin::Created,
            status: EntryStatus::Ok,
            reason: None,
            version: 1,
            mode: ParticlesMode::D2,
            emitting: true,
            amount: 8,
            one_shot: false,
            fixed_fps: 30,
            interpolate: true,
            fractional_delta: true,
            local: true,
            draw_order: ParticlesDrawOrder::Index,
            transform_align: ParticlesTransformAlign::Disabled,
            trails: false,
            trail_poses: 0,
            seed: 1,
            restarts: 0,
            emits: 0,
            process_requests: 0,
            process_material: None,
            draw_passes: vec![],
            subemitter: None,
            floats: Some(ParticleFloats {
                amount_ratio: 1.0,
                lifetime: 1.0,
                pre_process_time: 0.0,
                explosiveness: 0.0,
                randomness: 0.0,
                speed_scale: 1.0,
                collision_base_size: 1.0,
                trail_length: 0.0,
                interp_to_end: 0.0,
                request_process_time: 0.0,
                custom_aabb: [0.0; 6],
                emission_transform: [0.0; 12],
                emitter_velocity: [0.0; 3],
                trail_poses: vec![],
            }),
        }
    }

    #[test]
    fn particle_trails_skip_invalid_lengths_and_keep_state_baseline() {
        // Each row is (trails enabled, length, emitted calls, skipped calls).
        let cases: &[&[(bool, f32, usize, i64)]] = &[
            &[(false, 0.0, 0, 1), (false, 0.0, 0, 0), (false, 0.3, 1, 0)],
            &[(false, 0.3, 1, 0)],
            &[(true, 0.0, 0, 1), (true, 0.3, 1, 0), (false, 0.3, 1, 0)],
            &[(true, 0.3, 1, 0), (true, 0.0, 0, 1), (true, 0.3, 1, 0)],
            &[(false, 0.00998, 0, 1), (false, 0.01 - 1e-5, 1, 0)],
        ];
        for steps in cases {
            let mut planner = Planner::new();
            let mut state = ResolvedState::empty(19);
            state.particles.insert(1, emitter());
            let payloads = Payloads {
                provided: &HashMap::new(),
                library: &HashMap::new(),
                dynamic: &DynamicMeshes::default(),
                multimeshes: &MmStore::default(),
                particle_emits: &[],
                version: 19,
            };
            for &(trails, length, emitted, skipped) in *steps {
                let e = state.particles.get_mut(&1).unwrap();
                e.trails = trails;
                e.floats.as_mut().unwrap().trail_length = length;
                let mut ops = OpBuf::default();
                let mut counters = Counters::default();
                planner.apply_particles(
                    &state,
                    &payloads,
                    &mut ops,
                    &mut counters,
                    &BTreeSet::from([1]),
                );
                let expected = [
                    Op::ParticlesSetTrails as u32,
                    RidRef::Particles(planner.particles[&1].handle).word(),
                    trails as u32,
                    length.to_bits(),
                ];
                let calls: Vec<_> = ops
                    .words
                    .windows(4)
                    .filter(|w| w[..2] == expected[..2])
                    .collect();
                assert_eq!(
                    calls.len(),
                    emitted,
                    "trails={trails}, length={length}, steps={steps:?}",
                );
                if emitted == 1 {
                    assert_eq!(calls[0], expected);
                }
                assert_eq!(counters.pt_trails_skipped, skipped);
                let last = planner.particles[&1].last.as_ref().unwrap();
                assert_eq!(last.trails, trails);
                assert_eq!(last.floats.as_ref().unwrap().trail_length, length);
            }
        }
    }
}

#[cfg(test)]
#[path = "plan_psv_tests.rs"]
mod psv_tests;

#[cfg(test)]
// The shared fixture file (included by plan_skip_tests.rs) is used in part and owned by rs-core.
#[allow(dead_code, unused_imports, clippy::unnecessary_cast)]
#[path = "plan_skip_tests.rs"]
mod skip_tests;

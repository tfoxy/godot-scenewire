//! Meta schema checks and lifting, in `render-stream-2.ts`'s
//! exact check order: `checkSessionSchema`, `checkTransactionSchema` (with
//! `checkTextureEntrySchema`, `checkMeshEntrySchema`, `checkShaderEntrySchema`,
//! `checkMaterialEntrySchema`, `checkParamEntrySchema`), `checkResourceSchema`, `checkEndSchema`.
//! The first failing check produces the same code the TypeScript decoder reports, including the
//! self-coded `viewport-entry`, `publication-entry`, `canvas-entry`, `param-entry`, `shader-entry`
//! and `material-entry` (memory rs-schema-self-coded-errors).
//!
//! Integers: JSON numbers are doubles; a field the TypeScript checks with `Number.isInteger` is an
//! `i64` here. Ids are `u32` (state.rs's `Id`), so an id outside `0..=u32::MAX`, and any integer
//! outside `i64`, fails the check that asked for an integer (`validate`'s docs, "Deviations").

use crate::json::{js_cmp, Doc, Value};
use crate::state::*;
use crate::wire::{self, BlockDesc, BlockRange, BlockType, Error, F32s};
use std::cmp::Ordering;

mod fast;
mod keys;
use keys::*;
pub use keys::MESH_DYNAMIC_MODES;
pub use keys::DELIVERY_MODES;
pub use keys::mode_offers;
pub use keys::SABOTAGE_KINDS;
pub use keys::MULTIMESH_REASONS;
pub use keys::PARTICLES_REASONS;
pub use keys::SIZE_OVERRIDE_MAX;
pub use keys::SESSION_BLOCK_NAMES;
pub use keys::TRANSACTION_BLOCK_NAMES;
pub use keys::PT_F32_BLOCK;
pub use keys::VIEWPORT_F32_NAME;
pub use keys::TEXTURE_REASONS;
pub use keys::VIEWPORT_SESSION_REASONS;
pub use keys::MESH_REASONS;
pub use keys::SHADER_REASONS;
pub use keys::MATERIAL_REASONS;
pub(crate) use keys::PROCESS_BUILTIN_KEYS;
mod session;
use session::*;
pub use session::stretch_visible_size;
mod resources;
use resources::*;
mod transaction;
use transaction::*;
mod instances;
use instances::*;
mod records;
use records::*;
pub use records::preview_region_key;

// ------------------------------------------------------------------------------------- checker

/// An object's fields in a fixed key order, after `hasExactKeys` passed.
pub enum Fields<'a> {
    /// Flattened `[key, value, ...]` pairs straight from the document (no duplicate keys).
    Direct(&'a [Value]),
    /// Values after `JSON.parse`'s duplicate collapse.
    Owned(Vec<Value>),
}

impl Fields<'_> {
    #[inline]
    pub fn at(&self, i: usize) -> Value {
        match self {
            Fields::Direct(p) => p[2 * i + 1],
            Fields::Owned(v) => v[i],
        }
    }
}

const MAX_I64_F: f64 = 9223372036854775808.0;

/// Schema-check helpers over one parsed meta.
pub struct Ck<'a, 's> {
    pub doc: &'a Doc<'s>,
    pub offset: usize,
    /// A checked object repeated a key (so the text is not canonical).
    pub dups: bool,
    scratch: Vec<(Value, Value)>,
}

impl<'a, 's> Ck<'a, 's> {
    pub fn new(doc: &'a Doc<'s>, offset: usize) -> Self {
        Ck {
            doc,
            offset,
            dups: false,
            scratch: Vec::new(),
        }
    }

    /// `isPlainObject(v) && hasExactKeys(v, keys)`.
    pub fn fields(&mut self, v: Value, keys: &[&str]) -> Option<Fields<'a>> {
        let doc = self.doc;
        let e = doc.obj(v)?;
        if e.len() == 2 * keys.len() {
            for (i, k) in keys.iter().enumerate() {
                if doc.str_bytes(e[2 * i]) != Some(k.as_bytes()) {
                    return None;
                }
            }
            return Some(Fields::Direct(e));
        }
        if e.len() < 2 * keys.len() {
            return None;
        }
        // More entries than keys: only a duplicate collapse can make it match.
        let dups = doc.dedup_entries(v, &mut self.scratch);
        if self.scratch.len() != keys.len() {
            return None;
        }
        for (i, k) in keys.iter().enumerate() {
            if doc.str_bytes(self.scratch[i].0) != Some(k.as_bytes()) {
                return None;
            }
        }
        self.dups |= dups;
        Some(Fields::Owned(self.scratch.iter().map(|e| e.1).collect()))
    }

    #[inline]
    pub fn has_key(&self, v: Value, key: &str) -> bool {
        self.doc.get(v, key).is_some()
    }

    #[inline]
    pub fn null(&self, v: Value) -> bool {
        self.doc.is_null(v)
    }

    /// `Number.isInteger(v)`, within i64.
    #[inline]
    pub fn int(&self, v: Value) -> Option<i64> {
        let x = self.doc.as_num(v)?;
        if x.fract() != 0.0 || !x.is_finite() || x.abs() >= MAX_I64_F {
            return None;
        }
        Some(x as i64)
    }

    /// An integer >= `min` (as `isInt(v) && v >= min`).
    #[inline]
    pub fn int_ge(&self, v: Value, min: i64) -> Option<i64> {
        self.int(v).filter(|&x| x >= min)
    }

    /// A non-negative integer as u64.
    #[inline]
    pub fn uint(&self, v: Value) -> Option<u64> {
        self.int(v).filter(|&x| x >= 0).map(|x| x as u64)
    }

    /// An integer id (u32).
    #[inline]
    pub fn id(&self, v: Value) -> Option<u32> {
        self.int(v).and_then(|x| u32::try_from(x).ok())
    }

    /// An integer id >= 1.
    #[inline]
    pub fn id1(&self, v: Value) -> Option<u32> {
        self.id(v).filter(|&x| x >= 1)
    }

    /// `null` or an id >= 1: Some(None) / Some(Some(id)); None when neither.
    #[inline]
    pub fn opt_id1(&self, v: Value) -> Option<Option<u32>> {
        if self.null(v) {
            Some(None)
        } else {
            self.id1(v).map(Some)
        }
    }

    #[inline]
    pub fn boolean(&self, v: Value) -> Option<bool> {
        self.doc.as_bool(v)
    }

    #[inline]
    pub fn string(&self, v: Value) -> Option<&'a [u8]> {
        self.doc.str_bytes(v)
    }

    /// A string that state.rs can hold (valid UTF-8: no lone surrogate).
    #[inline]
    pub fn owned(&self, v: Value) -> Option<Box<str>> {
        self.doc.as_str(v).map(Box::from)
    }

    /// `isOneOf(v, options)`: the index of the matching option.
    #[inline]
    pub fn one_of(&self, v: Value, options: &[&'static str]) -> Option<usize> {
        let s = self.doc.str_bytes(v)?;
        options.iter().position(|o| o.as_bytes() == s)
    }

    #[inline]
    pub fn one_of_str(&self, v: Value, options: &[&'static str]) -> Option<&'static str> {
        self.one_of(v, options).map(|i| options[i])
    }

    #[inline]
    pub fn arr(&self, v: Value) -> Option<&'a [Value]> {
        self.doc.arr(v)
    }

    pub fn is_string_array(&self, v: Value) -> bool {
        self.arr(v)
            .is_some_and(|a| a.iter().all(|&x| self.string(x).is_some()))
    }

    pub fn string_vec(&self, v: Value) -> Vec<String> {
        self.arr(v)
            .map(|a| {
                a.iter()
                    .map(|&x| String::from_utf8_lossy(self.string(x).unwrap_or(b"")).into_owned())
                    .collect()
            })
            .unwrap_or_default()
    }

    /// `isIntArray(v)` into i64.
    pub fn int_array(&self, v: Value, out: &mut Vec<i64>) -> bool {
        out.clear();
        let Some(a) = self.arr(v) else { return false };
        for &x in a {
            match self.int(x) {
                Some(i) => out.push(i),
                None => return false,
            }
        }
        true
    }

    /// `isIntArray(v)` of ids, appended to `out`.
    pub fn id_array(&self, v: Value, out: &mut Vec<Id>) -> Option<Rng> {
        let a = self.arr(v)?;
        let start = out.len() as u32;
        for &x in a {
            match self.id(x) {
                Some(i) => out.push(i),
                None => {
                    out.truncate(start as usize);
                    return None;
                }
            }
        }
        Some(Rng {
            start,
            end: out.len() as u32,
        })
    }

    pub fn int_pair(&self, v: Value) -> Option<[i64; 2]> {
        let a = self.arr(v)?;
        if a.len() != 2 {
            return None;
        }
        Some([self.int(a[0])?, self.int(a[1])?])
    }

    /// `isLowerHex(v, 64)`.
    pub fn hash(&self, v: Value) -> Option<Hash> {
        let s = self.string(v)?;
        if s.len() != 64 {
            return None;
        }
        let t = std::str::from_utf8(s).ok()?;
        Hash::from_hex(t)
    }

    pub fn err(&self, code: &'static str, detail: impl AsRef<str>) -> Error {
        Error::new(
            code,
            format!("record at offset {}: {}", self.offset, detail.as_ref()),
        )
    }

    pub fn schema(&self, detail: impl AsRef<str>) -> Error {
        self.err("meta-schema", detail)
    }

    /// `checkBlocksField` then `checkFixedBlockNames`.
    fn blocks(
        &mut self,
        v: Value,
        names: &[&str],
        types: Option<&[BlockType]>,
        out: &mut Vec<BlockDesc>,
    ) -> Result<(), Error> {
        out.clear();
        let Some(a) = self.arr(v) else {
            return Err(self.schema("\"blocks\" is not an array"));
        };
        let mut found_names: Vec<Value> = Vec::with_capacity(a.len());
        for &entry in a {
            let Some(f) = self.fields(entry, BLOCK_KEYS) else {
                return Err(self.schema("a blocks[] entry has the wrong keys"));
            };
            let ty = self.string(f.at(1)).and_then(BlockType::parse);
            match (self.string(f.at(0)), ty, self.uint(f.at(2))) {
                (Some(_), Some(ty), Some(count)) => {
                    out.push(BlockDesc { ty, count });
                    found_names.push(f.at(0));
                }
                _ => return Err(self.schema("a blocks[] entry has an invalid field")),
            }
        }
        if out.len() != names.len() {
            return Err(self.schema(format!(
                "expected {} blocks ({}), got {}",
                names.len(),
                names.join(", "),
                out.len()
            )));
        }
        for (i, name) in names.iter().enumerate() {
            if self.string(found_names[i]) != Some(name.as_bytes()) {
                return Err(self.schema(format!(
                    "block {i} is named \"{}\", expected \"{name}\"",
                    self.lossy(found_names[i])
                )));
            }
            let expected = types.map(|t| t[i]).unwrap_or(BlockType::F32);
            if out[i].ty != expected {
                return Err(self.schema(format!(
                    "block \"{name}\" has type \"{}\", expected \"{}\"",
                    out[i].ty.as_str(),
                    expected.as_str()
                )));
            }
        }
        Ok(())
    }

    fn lossy(&self, v: Value) -> String {
        String::from_utf8_lossy(self.string(v).unwrap_or(b"?")).into_owned()
    }

    /// Strings in `a` are non-decreasing in JavaScript's default sort order.
    fn sorted_strings(&self, a: &[Value]) -> bool {
        a.windows(2).all(|w| {
            js_cmp(self.string(w[0]).unwrap(), self.string(w[1]).unwrap()) != Ordering::Greater
        })
    }
}

/// A `[start, end)` range into one of [`TxMeta`]'s shared buffers.
#[derive(Clone, Copy, PartialEq, Eq, Debug, Default)]
pub struct Rng {
    pub start: u32,
    pub end: u32,
}

impl Rng {
    #[inline]
    pub fn len(&self) -> usize {
        (self.end - self.start) as usize
    }
    #[inline]
    pub fn is_empty(&self) -> bool {
        self.end == self.start
    }
    #[inline]
    pub fn of<'a, T>(&self, v: &'a [T]) -> &'a [T] {
        &v[self.start as usize..self.end as usize]
    }
}


#[derive(Clone, Debug, PartialEq)]
pub struct StreamInfo {
    pub stream_id: String,
    pub connection: Option<i64>,
    /// "file" or "websocket".
    pub transport: &'static str,
    pub encoding: Encoding,
}

#[derive(Clone, Debug, PartialEq)]
pub struct Engine {
    pub version_string: String,
    pub sha256: String,
    pub display_server: String,
    pub rendering_driver: String,
    pub rendering_method: String,
}

#[derive(Clone, Debug, PartialEq)]
pub struct Capture {
    pub calibrator_version: i64,
    pub hooks_planned: Vec<String>,
    pub hooks_omitted: Vec<String>,
}

#[derive(Clone, Copy, Debug, PartialEq)]
pub struct Stretch {
    /// "disabled", "canvas_items" or "viewport".
    pub mode: &'static str,
    /// "ignore", "keep", "keep_width", "keep_height" or "expand".
    pub aspect: &'static str,
    /// "fractional" or "integer".
    pub scale_mode: &'static str,
}

#[derive(Clone, Debug, PartialEq)]
pub struct Viewport {
    pub canvas_cull_mask: i64,
    pub root_canvas: i64,
    pub logical_size: [i64; 2],
    pub stretch: Stretch,
    /// "observe", "enforce-min-size" or (/6) "presentation".
    pub root_size_policy: &'static str,
    /// /6 only.
    pub presentation_size: Option<[i64; 2]>,
    /// "match", "degenerate-visible" or "degenerate-window".
    pub host_size_status: &'static str,
    pub host_window_size: [i64; 2],
    /// /6 only.
    pub font_oversampling: Option<f64>,
    /// /6 only: (transforms, vertices).
    pub snap_2d: Option<(bool, bool)>,
}

#[derive(Clone, Debug, PartialEq)]
pub struct Resources {
    /// /2 and /3: the single payload schema string.
    pub payload: Option<String>,
    /// /4 and later: the sorted payload schema strings.
    pub payloads: Vec<String>,
    /// "out-of-band", "inline" or "mixed".
    pub delivery: &'static str,
    pub inline_max_bytes: i64,
    pub max_payload_bytes: i64,
    pub permitted_formats: Vec<String>,
    /// "http", "directory" or "none".
    pub fetch: &'static str,
    pub http_path: Option<String>,
    /// "none" or "bearer".
    pub auth: &'static str,
    /// /8 only (render-stream.md "Session record"): "off" or "engine".
    pub decode: Option<&'static str>,
    /// /9 only (render-stream.md "Session record"): the host's declared texture-delivery mode and
    /// encoder prefix.
    pub texture_delivery: Option<TextureDelivery>,
    /// /11 only (render-stream.md "Session record"): the host's mesh classification policy.
    pub mesh_dynamic: Option<MeshDynamic>,
}

/// `resources.mesh_dynamic`: `{"mode":"auto"|"off"|"all","frames":1..60,"max_bytes":>=0}`.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct MeshDynamic {
    pub mode: &'static str,
    pub frames: i64,
    pub max_bytes: i64,
}

/// `resources.texture_delivery`: `{"mode":<D1 mode>,"encoder":null|<params_id prefix>}`.
#[derive(Clone, Debug, PartialEq)]
pub struct TextureDelivery {
    pub mode: &'static str,
    pub encoder: Option<String>,
}

impl Resources {
    /// Whether the host delivers prepared ASTC variants in this session.
    pub fn astc_delivery(&self) -> bool {
        self.texture_delivery.as_ref().is_some_and(|d| d.mode == "astc")
    }
}

/// /8 only (render-stream.md "Session record"): the late-join adoption declaration,
/// `{"mode":"arm","frame":<int >= 1>}`; absent when the session says null (or below /8).
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct Adoption {
    pub frame: i64,
}

#[derive(Clone, Debug, PartialEq)]
pub struct Features {
    pub ops: Vec<String>,
    pub item_state: Vec<String>,
    /// /5 and later.
    pub canvas_state: Option<Vec<String>>,
    pub resources: Vec<String>,
    pub unsupported_resources: Vec<(String, &'static str)>,
    pub observed_unsupported_ops: Vec<String>,
    pub unobserved: Vec<String>,
    pub publication: String,
}

#[derive(Clone, Copy, Debug, PartialEq)]
pub struct Publication {
    /// "every-frame" or "rate".
    pub mode: &'static str,
    pub target_fps: Option<i64>,
    /// /7 only: the granted credit window, 1 or 2.
    pub credit_window: Option<i64>,
}

#[derive(Clone, Debug, PartialEq)]
pub struct Sabotage {
    pub kind: &'static str,
    pub frame: i64,
    pub op: Option<String>,
}

/// The session record: its typed meta and its five decoded blocks.
#[derive(Clone, Debug, PartialEq)]
pub struct Session {
    pub version: u8,
    pub protocol: String,
    pub session_id: String,
    pub stream: StreamInfo,
    pub engine: Engine,
    pub capture: Capture,
    pub viewport: Viewport,
    pub resources: Resources,
    /// /5 and later: "source", "params" or "exclude".
    pub shader_policy: Option<&'static str>,
    pub features: Features,
    /// /6 only (the top-level key, not `features.publication`).
    pub publication: Option<Publication>,
    pub sabotage: Option<Sabotage>,
    /// /8 only: `Some` when the session declares adoption (null otherwise, and below /8).
    pub adoption: Option<Adoption>,
    /// The session declared `unknown_item_policy: "skip"`.
    pub unknown_item_skip: bool,
    /// /16 only (render-stream.md "Session record"): always `Some` at /16.
    pub viewports: Option<ViewportsMode>,
    pub client_tweens: bool,
    /// The session granted input echo (render-stream.md "Input echo").
    pub input_echo: bool,
    /// The `canvas2d` grant (render-stream.md "Canvas 2D").
    pub canvas2d: Option<Canvas2dGrant>,
    /// Explicit rigid3d grant, of any version.
    pub rigid3d: bool,
    /// The granted version, 0 without a grant.
    pub(crate) rigid3d_version: u32,
    /// The `missing_resources` of versions 3 and 4, whose world blocks name meshes and textures;
    /// `None` in every other session.
    pub rigid3d_missing: Option<crate::rigid3d::MissingResources>,
    /// /21: opt-in advisory loading previews.
    pub loading_previews: Option<PreviewGrant>,
    pub client_flipbooks: bool,
    pub clear_color: [f32; 4],
    pub root_canvas_xform: [f32; 6],
    pub host_visible_rect: [f32; 4],
    pub host_final_xform: [f32; 6],
    pub content_scale_factor: f32,
}


/// A wire command op.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Op {
    Rect,
    TextureRect,
    TextureRectRegion,
    Msdf,
    Line,
    Polyline,
    Multiline,
    Circle,
    Primitive,
    Polygon,
    TriangleArray,
    NinePatch,
    Mesh,
    SetTransform,
    ClipIgnore,
    /// /11 only.
    Multimesh,
    /// /12 only (render-stream.md "Particles").
    Particles,
    Unsupported,
}

impl Op {
    pub fn parse(text: &[u8]) -> Option<Op> {
        Some(match text {
            b"add_rect" => Op::Rect,
            b"add_texture_rect" => Op::TextureRect,
            b"add_texture_rect_region" => Op::TextureRectRegion,
            b"add_msdf_texture_rect_region" => Op::Msdf,
            b"add_line" => Op::Line,
            b"add_polyline" => Op::Polyline,
            b"add_multiline" => Op::Multiline,
            b"add_circle" => Op::Circle,
            b"add_primitive" => Op::Primitive,
            b"add_polygon" => Op::Polygon,
            b"add_triangle_array" => Op::TriangleArray,
            b"add_nine_patch" => Op::NinePatch,
            b"add_mesh" => Op::Mesh,
            b"add_set_transform" => Op::SetTransform,
            b"add_clip_ignore" => Op::ClipIgnore,
            b"add_multimesh" => Op::Multimesh,
            b"add_particles" => Op::Particles,
            b"unsupported" => Op::Unsupported,
            _ => return None,
        })
    }
    pub fn as_str(self) -> &'static str {
        match self {
            Op::Rect => "add_rect",
            Op::TextureRect => "add_texture_rect",
            Op::TextureRectRegion => "add_texture_rect_region",
            Op::Msdf => "add_msdf_texture_rect_region",
            Op::Line => "add_line",
            Op::Polyline => "add_polyline",
            Op::Multiline => "add_multiline",
            Op::Circle => "add_circle",
            Op::Primitive => "add_primitive",
            Op::Polygon => "add_polygon",
            Op::TriangleArray => "add_triangle_array",
            Op::NinePatch => "add_nine_patch",
            Op::Mesh => "add_mesh",
            Op::SetTransform => "add_set_transform",
            Op::ClipIgnore => "add_clip_ignore",
            Op::Multimesh => "add_multimesh",
            Op::Particles => "add_particles",
            Op::Unsupported => "unsupported",
        }
    }
}

/// One wire command.
#[derive(Clone, Debug)]
pub struct CmdMeta {
    pub op: Op,
    /// aa (rect, line, polyline, multiline, circle), tile (texture_rect), transpose
    /// (texture_rect_region), draw_center (nine_patch), ignore (clip_ignore).
    pub b1: bool,
    /// transpose (texture_rect), clip_uv (texture_rect_region).
    pub b2: bool,
    pub tex: Option<Id>,
    pub n: u64,
    pub colors: u64,
    pub uvs: u64,
    pub indices: u64,
    pub count: i64,
    pub outline: i64,
    pub i: u64,
    pub f: u64,
    /// `add_mesh`'s mesh, `add_multimesh`'s multimesh, or `add_particles`' particles.
    pub mesh: Id,
    pub x_axis: Axis,
    pub y_axis: Axis,
    pub name: Option<Box<str>>,
    pub reason: UnsupportedCmdReason,
}

impl CmdMeta {
    fn new(op: Op) -> CmdMeta {
        CmdMeta {
            op,
            b1: false,
            b2: false,
            tex: None,
            n: 0,
            colors: 0,
            uvs: 0,
            indices: 0,
            count: 0,
            outline: 0,
            i: 0,
            f: 0,
            mesh: 0,
            x_axis: Axis::Stretch,
            y_axis: Axis::Stretch,
            name: None,
            reason: UnsupportedCmdReason::UnsupportedOp,
        }
    }

    /// `commandFloatCount` (saturating; offsets beyond u64 are never valid).
    pub fn float_count(&self) -> u64 {
        let s = |a: u64, b: u64| a.saturating_mul(b);
        match self.op {
            Op::Rect | Op::TextureRect => 8,
            Op::TextureRectRegion => 12,
            Op::Msdf => 14,
            Op::Line => 9,
            Op::Polyline | Op::Multiline => 1u64
                .saturating_add(s(2, self.n))
                .saturating_add(s(4, self.colors)),
            Op::Circle => 7,
            Op::Primitive | Op::Polygon | Op::TriangleArray => s(2, self.n)
                .saturating_add(s(4, self.colors))
                .saturating_add(s(2, self.uvs)),
            Op::NinePatch => 16,
            Op::Mesh => 10,
            Op::SetTransform => 6,
            Op::ClipIgnore | Op::Multimesh | Op::Particles | Op::Unsupported => 0,
        }
    }
}

#[derive(Clone, Debug)]
pub struct ParamMeta {
    pub name: Box<str>,
    pub ty: VariantType,
    pub n: u64,
    pub tex: Option<Id>,
    pub f: u64,
}

/// One complete pose, addressed in floats.
#[derive(Clone, Copy, Debug)]
pub struct SkeletonMeta {
    pub id: Id,
    pub bones: u64,
    pub f: u64,
}

impl SkeletonMeta {
    pub fn count(&self) -> Option<u64> {
        self.bones.checked_add(1)?.checked_mul(6)
    }
}

/// One complete point light addressed in floats.
#[derive(Clone, Copy, Debug)]
pub struct LightMeta {
    pub id: Id,
    pub canvas: Id,
    pub order: u64,
    pub blend: LightBlend,
    pub item_mask: u32,
    pub z: [i32; 2],
    pub layers: [i32; 2],
    pub texture: Id,
    pub f: u64,
}

/// A transaction's `root_view` as on the wire, plus its lifted colour.
#[derive(Clone, Copy, Debug)]
pub struct RootViewMeta {
    pub canvas_cull_mask: u32,
    pub snap_2d: [bool; 2],
    pub f: u64,
    /// Zero until the validator lifts it from `param_f64`.
    pub clear_color: [f32; 4],
}

#[derive(Clone, Debug)]
pub struct CanvasMeta {
    pub id: Id,
    pub origin: Origin,
    pub root: bool,
    pub attached: bool,
    /// /6 only.
    pub layer: Option<(i64, i64)>,
    pub items: Rng,
}

#[derive(Clone, Debug)]
pub struct ItemMeta {
    pub id: Id,
    pub origin: Origin,
    pub parent: Option<Parent>,
    pub children: Rng,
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
    pub material: Option<Id>,
    pub use_parent_material: bool,
    pub instance_params: Rng,
    /// /10 only: `None` is a null `canvas_group`.
    pub canvas_group: Option<CanvasGroupMeta>,
    /// /10 only: a non-null `copy_to_backbuffer`'s `f`.
    pub copy_to_backbuffer: Option<u64>,
    /// UIT, /11 only: the key is present (it is only ever `true`).
    pub use_identity_transform: bool,
    pub skeleton: Option<Id>,
    pub light_mask: u32,
    pub content_version: i64,
    pub commands: Option<Rng>,
}

/// A non-null /10 `canvas_group` (render-stream.md "Canvases and items"); its two floats, `clear_margin`
/// then `fit_margin`, are at `f` in `backbuffer_f32`.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct CanvasGroupMeta {
    pub mode: CanvasGroupMode,
    pub fit_empty: bool,
    pub blur_mipmaps: bool,
    pub f: u64,
}

#[derive(Clone, Debug)]
pub struct MeshMeta {
    pub id: Id,
    pub origin: Origin,
    pub adopted_content: Option<AdoptedContent>,
    pub status: EntryStatus,
    pub reason: Option<&'static str>,
    pub version: i64,
    pub f: Option<u64>,
    /// /11 only: the offset in `mesh_u8` of a dynamic mesh's bodies (`None` is a null `u8`).
    pub u8: Option<u64>,
    /// `body_sha256` is always `None` here: the validator fills it from `mesh_u8`.
    pub surfaces: Vec<MeshSurface>,
}

/// /11: one `multimeshes[]` entry, keys verbatim.
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct MultimeshMeta {
    pub id: Id,
    pub origin: Origin,
    pub status: EntryStatus,
    pub reason: Option<&'static str>,
    pub version: i64,
    pub mesh: Option<Id>,
    pub format: MultimeshFormat,
    pub colors: bool,
    pub custom: bool,
    pub instances: i64,
    pub visible: i64,
    /// Offset of the six custom-AABB floats in `mm_f32`.
    pub aabb_f: Option<u64>,
    /// Offset of the `instances × stride` buffer floats in `mm_f32` (`None`: "the floats you
    /// hold").
    pub buffer_f: Option<u64>,
}

impl MultimeshMeta {
    pub fn stride(&self) -> u64 {
        crate::state::multimesh_stride(self.colors, self.custom)
    }
    /// The buffer's float count, `instances × stride` (saturating).
    pub fn buffer_floats(&self) -> u64 {
        (self.instances.max(0) as u64).saturating_mul(self.stride())
    }
}

/// /12: one `particles[]` entry (render-stream.md "Particles"), keys verbatim.
#[derive(Clone, Debug, PartialEq)]
pub struct ParticlesMeta {
    pub id: Id,
    pub origin: Origin,
    pub status: EntryStatus,
    pub reason: Option<&'static str>,
    pub version: i64,
    pub mode: ParticlesMode,
    pub emitting: bool,
    pub amount: i64,
    pub one_shot: bool,
    pub fixed_fps: i64,
    pub interpolate: bool,
    pub fractional_delta: bool,
    pub local: bool,
    pub draw_order: ParticlesDrawOrder,
    pub transform_align: ParticlesTransformAlign,
    pub trails: bool,
    pub trail_poses: i64,
    pub seed: u32,
    pub restarts: i64,
    pub emits: i64,
    pub process_requests: i64,
    pub process_material: Option<Id>,
    pub draw_passes: Vec<Option<Id>>,
    pub subemitter: Option<Id>,
    /// Offset of the entry's floats in `pt_f32` (`None` on `freed`).
    pub f: Option<u64>,
}

impl ParticlesMeta {
    /// The entry's float count when `f` is non-null, 31 + 12 x `trail_poses` (saturating).
    pub fn float_count(&self) -> u64 {
        particles_float_count(self.trail_poses)
    }
}

/// /16: one `viewports[]` entry (render-stream.md "Non-root viewports"), keys verbatim. Its key
/// set and order are `meta-schema`; a value that breaks a type, enum or range is held in `bad`
/// (every other field then a placeholder) and reported as `viewport-entry` on the resolved state,
/// after /15's rules.
#[derive(Clone, Debug, PartialEq)]
pub struct ViewportMeta {
    pub id: Id,
    pub origin: Origin,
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
    pub msaa_2d: u8,
    pub canvas_cull_mask: u32,
    pub default_texture_filter: Filter,
    pub default_texture_repeat: Repeat,
    pub snap_2d: [bool; 2],
    pub canvases: Vec<ViewportCanvas>,
    /// Offset of the entry's floats in `viewport_f32`.
    pub f: u64,
    /// The first value error (`viewport-entry`), if any.
    pub bad: Option<Box<str>>,
}

impl ViewportMeta {
    /// The entry's float count in `viewport_f32`: 6 + 6 per `canvases` row.
    pub fn float_count(&self) -> u64 {
        6 + 6 * self.canvases.len() as u64
    }
}

/// /12: one `particle_emits[]` element (render-stream.md "Particles").
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct EmitMeta {
    pub particles: Id,
    pub restarts: i64,
    pub flags: u32,
    /// Offset of the element's 23 floats in `pt_f32`.
    pub f: u64,
}

#[derive(Clone, Debug)]
pub struct MaterialMeta {
    pub id: Id,
    pub origin: Origin,
    pub status: EntryStatus,
    pub reason: Option<&'static str>,
    pub version: i64,
    pub shader: Option<Id>,
    pub params: Rng,
}

#[derive(Clone, Debug)]
pub struct UnsupportedMeta {
    pub op: Box<str>,
    pub item: Option<i64>,
    pub reason: &'static str,
}

/// A checked transaction meta, in reusable buffers (cleared per record).
#[derive(Default, Debug)]
pub struct TxMeta {
    pub t_us: Option<i64>,
    pub seq: i64,
    pub frame: i64,
    pub encoding: Option<Encoding>,
    pub base_seq: Option<i64>,
    pub status: Option<TxStatus>,
    pub failures: Vec<Failure>,
    pub unsupported: Vec<UnsupportedMeta>,
    /// /11 (WB "Patched `unsupported`"): a patch's `unsupported` was `null`, "as the base"
    /// (`unsupported` is then empty here; the validator resolves it to the base's list).
    pub unsupported_null: bool,
    pub unknown_items: Option<UnknownItems>,
    /// P3-TM: `/10`'s `shader_time.f`, the host's shader time's offset in `param_f64`.
    pub shader_time_f: Option<u64>,
    /// /13: `predict_check`, the XXH64 of the
    /// reconstructed `mesh_f32` ‖ `mesh_u8` ‖ `mm_f32` ‖ `skeleton_f32`.
    pub predict_check: Option<u64>,
    /// `canvas2d`: `globals`, `removed_globals` and `root_view` (each absent without the grant).
    pub globals: Vec<ParamMeta>,
    pub removed_globals: Vec<Box<str>>,
    pub root_view: Option<RootViewMeta>,
    pub skeletons: Vec<SkeletonMeta>,
    pub removed_skeletons: Vec<i64>,
    pub skeleton_f32: Option<usize>,
    pub lights: Vec<LightMeta>,
    pub removed_lights: Vec<i64>,
    pub light_f32: Option<usize>,
    /// `canvas2d`: for each `textures` entry with maps, its index there and its `f`.
    pub map_shading: Vec<(u32, u64)>,
    pub default_texture_filter: Option<Filter>,
    pub default_texture_repeat: Option<Repeat>,
    pub removed_canvases: Vec<i64>,
    pub removed_items: Vec<i64>,
    pub removed_textures: Vec<i64>,
    pub removed_meshes: Vec<i64>,
    pub removed_shaders: Vec<i64>,
    pub removed_materials: Vec<i64>,
    /// /11: `removed_multimeshes` (absent when empty).
    pub removed_multimeshes: Vec<i64>,
    /// /12: `removed_particles` (absent when empty).
    pub removed_particles: Vec<i64>,
    pub canvases: Vec<CanvasMeta>,
    pub items: Vec<ItemMeta>,
    pub cmds: Vec<CmdMeta>,
    pub ids: Vec<Id>,
    pub params: Vec<ParamMeta>,
    /// PH2: the previous transaction's parameter names, by position in `params`: the fast parser
    /// takes the one at its position when the name is the same, instead of allocating it again
    /// (a material changing every transaction re-sends the same names in the same order).
    pub(crate) name_spare: Vec<Box<str>>,
    pub textures: Vec<Texture>,
    pub meshes: Vec<MeshMeta>,
    pub shaders: Vec<Shader>,
    pub materials: Vec<MaterialMeta>,
    /// /11: `multimeshes` (absent when empty).
    pub multimeshes: Vec<MultimeshMeta>,
    /// /12: `particles` and `particle_emits` (each absent when empty).
    pub particles: Vec<ParticlesMeta>,
    pub particle_emits: Vec<EmitMeta>,
    /// /16 (render-stream.md "Non-root viewports"): `removed_viewports` and `viewports` (each
    /// absent when empty).
    pub removed_viewports: Vec<i64>,
    pub viewports: Vec<ViewportMeta>,
    pub blocks: Vec<BlockDesc>,
    /// /12: `blocks` lists the optional `pt_f32` (at [`PT_F32_BLOCK`]).
    pub has_pt_f32: bool,
    /// /16: the optional `viewport_f32` after `pt_f32` when present.
    pub has_viewport_f32: bool,
    pub(crate) has_rigid3d: bool,
    pub(crate) rigid3d: Option<Box<crate::rigid3d::World>>,
    /// The session's grant, not a property of one record: [`TxMeta::clear`] keeps it.
    pub(crate) rigid3d_version: u32,
    pub(crate) rigid3d_named: Option<Box<crate::rigid3d::materials::World>>,
    pub(crate) rigid3d_scene: Option<Box<crate::rigid3d::scene::World>>,
}

impl TxMeta {
    pub(crate) fn clear(&mut self) {
        self.t_us = None;
        self.failures.clear();
        self.unsupported.clear();
        self.unsupported_null = false;
        self.unknown_items = None;
        self.shader_time_f = None;
        self.predict_check = None;
        self.globals.clear();
        self.removed_globals.clear();
        self.root_view = None;
        self.skeletons.clear();
        self.removed_skeletons.clear();
        self.skeleton_f32 = None;
        self.lights.clear();
        self.removed_lights.clear();
        self.light_f32 = None;
        self.map_shading.clear();
        self.removed_canvases.clear();
        self.removed_items.clear();
        self.removed_textures.clear();
        self.removed_meshes.clear();
        self.removed_shaders.clear();
        self.removed_materials.clear();
        self.removed_multimeshes.clear();
        self.removed_particles.clear();
        self.canvases.clear();
        self.items.clear();
        self.cmds.clear();
        self.ids.clear();
        self.name_spare.clear();
        self.name_spare.extend(self.params.drain(..).map(|p| p.name));
        self.textures.clear();
        self.meshes.clear();
        self.shaders.clear();
        self.materials.clear();
        self.multimeshes.clear();
        self.particles.clear();
        self.particle_emits.clear();
        self.removed_viewports.clear();
        self.viewports.clear();
        self.blocks.clear();
        self.has_pt_f32 = false;
        self.has_viewport_f32 = false;
        self.has_rigid3d = false;
        self.rigid3d = None;
        self.rigid3d_named = None;
        self.rigid3d_scene = None;
    }

    /// Read the `rigid3d` block of later transactions as `version` 3 or 4, else as version 1. The
    /// block carries no version of its own, so whoever read the session states it.
    pub fn expect_rigid3d(&mut self, version: u32) {
        self.rigid3d_version = version;
    }

    /// /12: `pt_f32`'s descriptor, when the transaction lists it.
    pub fn pt_f32(&self) -> Option<&BlockDesc> {
        self.has_pt_f32.then(|| &self.blocks[PT_F32_BLOCK])
    }

    /// /16: the index of `viewport_f32` in `blocks`, when the transaction lists it.
    pub fn viewport_f32_index(&self) -> Option<usize> {
        self.has_viewport_f32.then(|| PT_F32_BLOCK + usize::from(self.has_pt_f32))
    }

    /// The predictor passes an invalid partition through unchanged so validation
    /// can diagnose the offset or block length after the checksum.
    pub fn skeleton_layout(&self, count: usize) -> Result<(), &'static str> {
        let mut at = 0u64;
        for pose in &self.skeletons {
            if pose.f != at {
                return Err("skeleton-offset");
            }
            at = pose.count().and_then(|n| at.checked_add(n)).ok_or("viewport-offset")?;
        }
        if at != count as u64 || self.skeleton_f32.is_some() == self.skeletons.is_empty() {
            return Err("viewport-offset");
        }
        Ok(())
    }

    pub fn light_layout(&self, count: usize) -> Result<(), &'static str> {
        let mut at = 0u64;
        for light in &self.lights {
            if light.f != at {
                return Err("light-offset");
            }
            at += 15;
        }
        if at != count as u64 || self.light_f32.is_some() == self.lights.is_empty() {
            return Err("viewport-offset");
        }
        Ok(())
    }

    /// A transaction block's name by index (for messages).
    pub fn block_name(&self, i: usize) -> &'static str {
        if self.has_rigid3d && i == self.blocks.len() - 1 {
            "rigid3d"
        } else if self.light_f32 == Some(i) {
            "light_f32"
        } else if self.skeleton_f32 == Some(i) {
            "skeleton_f32"
        } else if self.viewport_f32_index() == Some(i) {
            VIEWPORT_F32_NAME
        } else {
            TRANSACTION_BLOCK_NAMES.get(i).copied().unwrap_or("?")
        }
    }
    fn valid_rigid3d_count(&self, count: u64) -> bool {
        use crate::rigid3d::{self, BROWSER_VERSION, SCENE_VERSION};
        match self.rigid3d_version {
            SCENE_VERSION => rigid3d::scene::valid_count(count),
            BROWSER_VERSION => rigid3d::materials::valid_count(count),
            _ => rigid3d::valid_count(count),
        }
    }

    fn decode_rigid3d(
        &mut self,
        record: &[u8],
        offset: usize,
        blocks: &[BlockRange],
    ) -> Result<(), Error> {
        // Without the feature no session grants rigid3d, and the validator refuses the block.
        if cfg!(feature = "rigid3d") && self.has_rigid3d {
            let b = blocks.last().unwrap();
            let bytes = &record[b.start..b.start + b.len];
            use crate::rigid3d::{self, BROWSER_VERSION, SCENE_VERSION};
            match self.rigid3d_version {
                SCENE_VERSION => {
                    self.rigid3d_scene = Some(Box::new(rigid3d::scene::decode(bytes, offset)?));
                }
                BROWSER_VERSION => {
                    self.rigid3d_named = Some(Box::new(rigid3d::materials::decode(bytes, offset)?));
                }
                _ => self.rigid3d = Some(Box::new(rigid3d::decode(bytes, offset)?)),
            }
        }
        Ok(())
    }

    pub fn encoding(&self) -> Encoding {
        self.encoding.unwrap_or(Encoding::Full)
    }
    pub fn is_full(&self) -> bool {
        self.encoding() == Encoding::Full
    }
}



#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct ResourceMeta {
    pub hash: Hash,
    pub bytes: i64,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct EndMeta {
    pub transactions: i64,
    /// "shutdown" or "disarm".
    pub reason: &'static str,
    /// bytes_total, encode_ns_total, snapshot_ns_total, diff_ns_total, max_record_bytes,
    /// full_transactions, patch_transactions, resource_records, resource_bytes.
    pub stats: [i64; 9],
}

/// A `resource_hint`'s `cause` (render-stream.md "Resource hint and unhint records"), in the spec's spelling order.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum HintCause {
    Create,
    Warm,
    Predicted,
    Integrator,
}

impl HintCause {
    pub const ALL: &'static [HintCause] = &[
        HintCause::Create,
        HintCause::Warm,
        HintCause::Predicted,
        HintCause::Integrator,
    ];
    pub fn as_str(self) -> &'static str {
        match self {
            HintCause::Create => "create",
            HintCause::Warm => "warm",
            HintCause::Predicted => "predicted",
            HintCause::Integrator => "integrator",
        }
    }
}

/// A /15 `resource_hint` record (render-stream.md "Resource hint and unhint records"): the `ok` image texture
/// entry fields of `hash`, plus the texture's pristine `path`, the `cause` and the `priority`
/// (lower is sooner). `kind` is always `texture`.
#[derive(Clone, Debug, PartialEq)]
pub struct ResourceHint {
    pub hash: Hash,
    pub format: Box<str>,
    pub source_format: Option<Box<str>>,
    pub width: i64,
    pub height: i64,
    pub mipmaps: bool,
    pub payload_bytes: i64,
    pub variants: Vec<TextureVariant>,
    pub path: Option<Box<str>>,
    pub cause: HintCause,
    pub priority: i64,
}

/// Negotiated maximum sides for page and region previews.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct PreviewGrant {
    pub page: u32,
    pub region: u32,
}

/// A region in logical texture pixels; `None` identifies the page preview.
pub type PreviewRegion = [u32; 4];

/// Straight RGBA8 texels for a decoded image hash; advisory and never a cached payload.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct LoadingPreview {
    pub hash: Hash,
    pub region: Option<PreviewRegion>,
    pub width: u32,
    pub height: u32,
    pub rgba: Vec<u8>,
}

// ------------------------------------------------------------------------------------- decodeRecord

/// What a record decoded as. A transaction's fields are in the caller's [`TxMeta`].
#[derive(Debug)]
pub enum Decoded {
    Tween(Box<crate::tweens::Record>),
    Flipbook(Box<crate::flipbooks::Record>),
    Session(Box<Session>),
    Transaction,
    Resource(ResourceMeta),
    End(EndMeta),
    /// TAG1 (/13 only): an `item_meta` record, record-locally valid ([`crate::item_meta`]).
    ItemMeta(Box<crate::item_meta::ItemMetaRecord>),
    /// /15 only: a `resource_hint` record, record-locally valid.
    ResourceHint(Box<ResourceHint>),
    /// /15 only: a `resource_unhint` record's hash.
    ResourceUnhint(Hash),
    LoadingPreview(LoadingPreview),
    /// An `input_echo_ready` record ([`crate::input_echo`]).
    InputEchoReady(crate::input_echo::Ready),
    /// An associated `input_echo` record ([`crate::input_echo`]).
    InputEcho(Box<crate::input_echo::Record>),
}

/// Reusable storage for [`decode_record`].
#[derive(Default)]
pub struct DecodeBufs {
    pub json: Option<crate::json::Buffers>,
    pub descs: Vec<BlockDesc>,
    pub blocks: Vec<BlockRange>,
}

/// Every byte is printable ASCII (0x20..=0x7e).
pub fn printable_ascii(bytes: &[u8]) -> bool {
    // Branch-free per 32-byte chunk (vectorizes), early exit per chunk.
    let mut chunks = bytes.chunks_exact(32);
    for c in &mut chunks {
        let mut bad = 0u8;
        for &b in c {
            bad |= (b.wrapping_sub(0x20) >= 0x5f) as u8;
        }
        if bad != 0 {
            return false;
        }
    }
    chunks
        .remainder()
        .iter()
        .all(|&b| b.wrapping_sub(0x20) < 0x5f)
}

/// `decodeRecord()`: framing, `meta-json`, the schema checks, `meta-noncanonical`, then block
/// framing. `record` is one whole record (its `record_len` prefix included); `offset` is its
/// offset in the recording (messages only). On success `bufs.blocks` holds the block ranges.
pub fn decode_record(
    record: &[u8],
    offset: usize,
    version: u8,
    bufs: &mut DecodeBufs,
    tx: &mut TxMeta,
) -> Result<Decoded, Error> {
    decode_record_with(record, offset, version, bufs, tx, true)
}

/// [`decode_record`], optionally without the transaction fast path (`fast::transaction`), which
/// only ever accepts what the general path accepts and then fills `tx` identically.
pub fn decode_record_with(
    record: &[u8],
    offset: usize,
    version: u8,
    bufs: &mut DecodeBufs,
    tx: &mut TxMeta,
    fast_path: bool,
) -> Result<Decoded, Error> {
    if version != wire::LATEST {
        return Err(Error::new(
            "meta-schema",
            format!("unknown protocol render-stream/{version}"),
        ));
    }
    let frame = wire::frame(record, offset)?;
    if frame.meta.starts_with(b"{\"type\":\"tween\"") {
        return crate::tweens::decode(record, offset, bufs).map(|r| Decoded::Tween(Box::new(r)));
    }
    if fast_path
        && frame.meta.starts_with(b"{\"type\":\"transaction\",")
        && fast::transaction(frame.meta, tx).is_some()
    {
        let names = |i: usize| tx.block_name(i);
        bufs.descs.clear();
        bufs.descs.extend_from_slice(&tx.blocks);
        wire::read_blocks(
            record,
            &frame,
            &tx.blocks,
            &names,
            offset,
            true,
            &mut bufs.blocks,
        )?;
        tx.decode_rigid3d(record, offset, &bufs.blocks)?;
        return Ok(Decoded::Transaction);
    }
    if !printable_ascii(frame.meta) {
        return Err(Error::new(
            "meta-json",
            format!("record at offset {offset}: meta contains a non-printable-ASCII byte"),
        ));
    }
    let doc = match Doc::parse_with(frame.meta, bufs.json.take().unwrap_or_default()) {
        Ok(d) => d,
        Err(e) => {
            bufs.json = Some(e.buffers);
            return Err(Error::new(
                "meta-json",
                format!("record at offset {offset}: {}", e.message),
            ));
        }
    };
    let result = check_meta(&doc, offset, tx, &mut bufs.descs);
    let canonical = doc.lexically_canonical();
    bufs.json = Some(doc.into_buffers());
    let (decoded, dups) = result?;
    if dups || !canonical {
        return Err(Error::new(
            "meta-noncanonical",
            format!("record at offset {offset}: meta is not canonical JSON"),
        ));
    }
    let names = |i: usize| {
        match &decoded {
            Decoded::Session(_) => SESSION_BLOCK_NAMES
                .get(i)
                .copied()
                .unwrap_or("?"),
            Decoded::Transaction => tx.block_name(i),
            Decoded::Resource(_) => "payload",
            Decoded::LoadingPreview(_) => "rgba8",
            Decoded::Tween(_) => "tween_f32",
            Decoded::Flipbook(_)
            | Decoded::End(_)
            | Decoded::ItemMeta(_)
            | Decoded::ResourceHint(_)
            | Decoded::ResourceUnhint(_)
            | Decoded::InputEchoReady(_)
            | Decoded::InputEcho(_) => "?",
        }
    };
    let descs = std::mem::take(&mut bufs.descs);
    let zero_runs = matches!(decoded, Decoded::Transaction);
    let r = wire::read_blocks(
        record,
        &frame,
        &descs,
        &names,
        offset,
        zero_runs,
        &mut bufs.blocks,
    );
    bufs.descs = descs;
    r?;
    if zero_runs {
        tx.decode_rigid3d(record, offset, &bufs.blocks)?;
    }
    let mut decoded = decoded;
    if let Decoded::LoadingPreview(p) = &mut decoded {
        let b = &bufs.blocks[0];
        p.rgba.extend_from_slice(&record[b.start..b.start + b.len]);
    }
    if let Decoded::Session(s) = &mut decoded {
        let b = |i: usize| {
            F32s(&record[bufs.blocks[i].start..bufs.blocks[i].start + bufs.blocks[i].len])
        };
        s.clear_color = b(0).arr::<4>(0);
        s.root_canvas_xform = b(1).arr::<6>(0);
        s.host_visible_rect = b(2).arr::<4>(0);
        s.host_final_xform = b(3).arr::<6>(0);
        s.content_scale_factor = b(4).get(0);
    }
    Ok(decoded)
}

/// `checkMetaSchema`: returns the decoded kind and whether a checked object repeated a key.
/// Reads the unpredicted transaction built by the synthetic writer in carried-state tests.
#[cfg(test)]
pub(crate) fn plain_transaction_for_test(
    record: &[u8],
    tx: &mut TxMeta,
) -> Result<Vec<BlockRange>, Error> {
    let frame = wire::frame(record, 0)?;
    let doc = Doc::parse_with(frame.meta, Default::default())
        .map_err(|e| Error::new("meta-json", e.message))?;
    check_transaction(&mut Ck::new(&doc, 0), doc.root(), tx)?;
    let mut blocks = Vec::new();
    wire::read_blocks(
        record,
        &frame,
        &tx.blocks,
        &|i| tx.block_name(i),
        0,
        false,
        &mut blocks,
    )?;
    Ok(blocks)
}

fn check_meta(
    doc: &Doc,
    offset: usize,
    tx: &mut TxMeta,
    descs: &mut Vec<BlockDesc>,
) -> Result<(Decoded, bool), Error> {
    let mut ck = Ck::new(doc, offset);
    let meta = doc.root();
    if doc.obj(meta).is_none() {
        return Err(ck.schema("meta is not a JSON object"));
    }
    let ty = doc.get(meta, "type").and_then(|v| doc.str_bytes(v));
    let decoded = match ty {
        Some(b"session") => Decoded::Session(Box::new(check_session(&mut ck, meta, descs)?)),
        Some(b"transaction") => {
            check_transaction(&mut ck, meta, tx)?;
            descs.clear();
            descs.extend_from_slice(&tx.blocks);
            Decoded::Transaction
        }
        Some(b"resource") => Decoded::Resource(check_resource(&mut ck, meta, descs)?),
        Some(b"loading_preview") => {
            Decoded::LoadingPreview(check_loading_preview(&mut ck, meta, descs)?)
        }
        Some(b"flipbook") => {
            descs.clear();
            Decoded::Flipbook(Box::new(crate::flipbooks::check_record(&mut ck, meta)?))
        }
        Some(b"input_echo_ready") => {
            descs.clear();
            Decoded::InputEchoReady(crate::input_echo::check_ready(&mut ck, meta)?)
        }
        Some(b"input_echo") => {
            descs.clear();
            Decoded::InputEcho(Box::new(crate::input_echo::check_record(&mut ck, meta)?))
        }
        Some(b"end") => Decoded::End(check_end(&mut ck, meta, descs)?),
        Some(b"item_meta") => Decoded::ItemMeta(Box::new(crate::item_meta::check_record(
            &mut ck, meta, descs,
        )?)),
        Some(b"resource_hint") => {
            Decoded::ResourceHint(Box::new(check_resource_hint(&mut ck, meta, descs)?))
        }
        Some(b"resource_unhint") => {
            Decoded::ResourceUnhint(check_resource_unhint(&mut ck, meta, descs)?)
        }
        _ => {
            let shown = doc
                .get(meta, "type")
                .map(|v| lossy(&ck, v))
                .unwrap_or_else(|| "undefined".into());
            return Err(ck.schema(format!("unknown \"type\" {shown}")));
        }
    };
    Ok((decoded, ck.dups))
}

#[cfg(test)]
mod stretch_visible_tests {
    use super::{stretch_visible_size, Stretch};

    fn s(mode: &'static str, aspect: &'static str) -> Stretch {
        Stretch {
            mode,
            aspect,
            scale_mode: "fractional",
        }
    }

    #[test]
    fn expand_widens_in_the_engines_float32() {
        let e = s("canvas_items", "expand");
        let hd = [1920, 1080];
        assert_eq!(stretch_visible_size(&e, hd, [1920, 1080]), [1920.0, 1080.0]);
        assert_eq!(stretch_visible_size(&e, hd, [2340, 1080]), [2340.0, 1080.0]);
        assert_eq!(stretch_visible_size(&e, hd, [2520, 1080]), [2520.0, 1080.0]);
        assert_eq!(stretch_visible_size(&e, hd, [1170, 540]), [2340.0, 1080.0]);
        // float32 floors these to W - 1 (1920..2600 even).
        for w in [1940, 2234, 2260, 2382, 2504, 2530] {
            assert_eq!(stretch_visible_size(&e, hd, [w, 1080])[0], (w - 1) as f64);
        }
        // taller than 16:9: expand heightens.
        assert_eq!(stretch_visible_size(&e, hd, [1920, 1440]), [1920.0, 1440.0]);
    }

    #[test]
    fn keep_ignore_and_disabled_stay_logical() {
        let hd = [1920, 1080];
        for st in [
            s("canvas_items", "keep"),
            s("canvas_items", "ignore"),
            s("disabled", "expand"),
            s("viewport", "expand"),
        ] {
            assert_eq!(stretch_visible_size(&st, hd, [2340, 1080]), [1920.0, 1080.0]);
        }
        assert_eq!(
            stretch_visible_size(&s("canvas_items", "keep_width"), hd, [2340, 1080]),
            [1920.0, 1080.0]
        );
        assert_eq!(
            stretch_visible_size(&s("canvas_items", "keep_height"), hd, [2340, 1080]),
            [2340.0, 1080.0]
        );
    }
}

#[cfg(test)]
mod opacity_schema_tests {
    use super::*;

    #[test]
    fn only_uastc_can_carry_basis_opacity() {
        for encoding in ["uastc", "etc1s"] {
            let json = format!(
                r#"[{{"encoding":"{encoding}","hash":"{}","payload_bytes":30,"format":null,"params":"basisu-1.60/uastc-l1/zstd6/linear","opacity":{{"hash":"{}","payload_bytes":18}}}}]"#,
                "11".repeat(32),
                "22".repeat(32),
            );
            let doc = Doc::parse(json.as_bytes()).ok().unwrap();
            let mut ck = Ck::new(&doc, 0);
            let result = check_variants(&mut ck, doc.root(), "test");
            if encoding == "uastc" {
                assert_eq!(result.unwrap()[0].opacity, Some((Hash([0x22; 32]), 18)));
            } else {
                assert_eq!(result.unwrap_err().code, "meta-schema");
            }
        }
    }

    #[test]
    fn block_opacity_variant_is_accepted() {
        let bytes = br#"[{"encoding":"block","hash":"1111111111111111111111111111111111111111111111111111111111111111","payload_bytes":30,"format":"DXT5","params":null,"opacity":{"hash":"2222222222222222222222222222222222222222222222222222222222222222","payload_bytes":18}}]"#;
        let doc = Doc::parse(bytes).ok().unwrap();
        let mut ck = Ck::new(&doc, 0);
        assert!(check_variants(&mut ck, doc.root(), "test").is_ok());
    }
}

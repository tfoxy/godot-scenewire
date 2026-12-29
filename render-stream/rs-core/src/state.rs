//! The resolved render-stream state, as `render-stream-2.ts`'s `ResolvedState` and
//! `ResolvedTransaction.state` hold it ("Decoded and resolved forms").
//!
//! This module is the contract between the decoder (`wire`, `meta`, `validate`) and its consumers
//! (`canon` for the cross-checks, `apply` for D7's applier). The decoder fills it; nothing else
//! writes it. Every float is the wire's float32 (or float64 for params) exactly; every list keeps
//! the wire's order; maps are keyed by wire id, so iteration is ascending id order, which is the
//! order the resolved form lists entries in.

pub use crate::idtable::IdTable;

pub type Id = u32;

/// SHA-256 digest bytes. Hex is lowercase on the wire and in every resolved form.
#[derive(Clone, Copy, PartialEq, Eq, PartialOrd, Ord, Debug, Default)]
pub struct Hash(pub [u8; 32]);

/// G7o3: a hash table keyed by a SHA-256 digest hashes its first 8 bytes (equal digests hash
/// equally; the table's own hasher still mixes them), not all 32 plus a length.
impl std::hash::Hash for Hash {
    #[inline]
    fn hash<H: std::hash::Hasher>(&self, state: &mut H) {
        let mut b = [0u8; 8];
        b.copy_from_slice(&self.0[..8]);
        state.write_u64(u64::from_le_bytes(b));
    }
}

impl Hash {
    pub fn to_hex(&self) -> String {
        const DIGITS: &[u8; 16] = b"0123456789abcdef";
        let mut out = String::with_capacity(64);
        for b in self.0 {
            out.push(DIGITS[(b >> 4) as usize] as char);
            out.push(DIGITS[(b & 15) as usize] as char);
        }
        out
    }
    /// 64 lowercase hex digits, or None.
    pub fn from_hex(text: &str) -> Option<Hash> {
        let bytes = text.as_bytes();
        if bytes.len() != 64 {
            return None;
        }
        let digit = |c: u8| match c {
            b'0'..=b'9' => Some(c - b'0'),
            b'a'..=b'f' => Some(c - b'a' + 10),
            _ => None,
        };
        let mut out = [0u8; 32];
        for i in 0..32 {
            out[i] = (digit(bytes[2 * i])? << 4) | digit(bytes[2 * i + 1])?;
        }
        Some(Hash(out))
    }
}

macro_rules! wire_enum {
    ($(#[$m:meta])* $name:ident { $($variant:ident = $text:literal),+ $(,)? }) => {
        $(#[$m])*
        #[derive(Clone, Copy, PartialEq, Eq, Hash, Debug)]
        pub enum $name { $($variant),+ }
        impl $name {
            pub const ALL: &'static [$name] = &[$($name::$variant),+];
            pub fn as_str(self) -> &'static str {
                match self { $($name::$variant => $text),+ }
            }
            pub fn parse(text: &str) -> Option<$name> {
                match text { $($text => Some($name::$variant),)+ _ => None }
            }
        }
    };
}

mod canvas;
mod canvas2d;
mod material;
mod mesh;
mod particles;
mod texture;
mod viewport;

pub use canvas::{
    Axis, Canvas, CanvasGroup, CanvasGroupMode, Command, Commands, Item, Parent, ParentKind, Span,
    UnsupportedCmdReason,
};
pub use canvas2d::{CanvasMaps, Canvas2dGrant, MipmapBlend, RootView, Skeleton, Light, LightBlend, light_unsupported_op};
pub use material::{
    assign_params, BlendMode, Builtin, DefaultTexture, LightMode, Material, Param, ParamValue,
    Shader, ShaderMode, ShaderSource, ShaderUse, VariantType,
};
pub use mesh::{multimesh_stride, Mesh, MeshSurface, Multimesh, MultimeshFormat, Primitive};
pub use particles::{
    particles_float_count, CollisionMode, EmissionShape, ParticleEmit, ParticleFlag,
    ParticleFloats, Particles, ParticlesDrawOrder, ParticlesMode, ParticlesTransformAlign,
    ProcessBuiltin, ProcessParam, SubEmitterMode, PARTICLE_EMIT_FLOATS,
};
pub use texture::{
    astc4096_size, CanvasTexture, PendingVariants, Texture, TextureKind, TextureVariant,
    VariantEncoding, ASTC_LIMIT,
};
pub use viewport::{ViewportCanvas, ViewportClear, ViewportSurface, ViewportUpdate, ViewportsMode};

wire_enum!(Origin { Created = "created", RootQuery = "root-query", Adopted = "adopted" });
// where an adopted texture's or mesh's content came from.
wire_enum!(AdoptedContent { Current = "current", Creation = "creation" });
wire_enum!(Encoding { Full = "full", Patch = "patch" });
wire_enum!(TxStatus { Ok = "ok", CaptureFailure = "capture-failure" });
wire_enum!(Filter {
    Default = "default",
    Nearest = "nearest",
    Linear = "linear",
    NearestMipmaps = "nearest_mipmaps",
    LinearMipmaps = "linear_mipmaps",
    NearestMipmapsAnisotropic = "nearest_mipmaps_anisotropic",
    LinearMipmapsAnisotropic = "linear_mipmaps_anisotropic",
});
wire_enum!(Repeat { Default = "default", Disabled = "disabled", Enabled = "enabled", Mirror = "mirror" });
wire_enum!(EntryStatus { Ok = "ok", Unsupported = "unsupported", Freed = "freed" });

#[derive(Clone, PartialEq, Debug)]
pub struct Failure {
    pub reason: &'static str,
    pub detail: Box<str>,
}

#[derive(Clone, PartialEq, Eq, Debug)]
pub struct UnsupportedEntry {
    pub op: Box<str>,
    pub item: Option<Id>,
    /// The wire's reason spelling.
    pub reason: &'static str,
}

/// The per-transaction account of a skip session.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct UnknownItems {
    pub unknown_rids: i64,
    pub withheld_items: i64,
    pub withheld_commands: i64,
    pub unknown_calls: i64,
}

/// The resolved state after the last accepted transaction (`state(seq)`), plus that
/// transaction's complete, never-patched fields.
#[derive(Clone, PartialEq, Debug)]
pub struct ResolvedState {
    /// The protocol version the state was decoded at (2 to 8): it selects which keys the resolved
    /// form carries (meshes from 4, shaders/materials/canvas modulate/item material from 5, canvas
    /// layer from 6).
    pub version: u8,
    pub seq: i64,
    pub frame: i64,
    pub encoding: Encoding,
    pub status: TxStatus,
    pub failures: Vec<Failure>,
    pub unsupported: Vec<UnsupportedEntry>,
    pub unknown_items: Option<UnknownItems>,
    /// P3-TM (render-stream/10): the host's shader time for this transaction (Godot's
    /// `RasterizerGLES3::time_total`), present exactly when the state holds an `ok` shader whose
    /// `uses` names `time`. `None` below /10 and on a TIME-free state.
    pub shader_time: Option<f64>,
    pub default_texture_filter: Filter,
    pub default_texture_repeat: Repeat,
    pub canvases: IdTable<Canvas>,
    pub items: IdTable<Item>,
    pub textures: IdTable<Texture>,
    pub meshes: IdTable<Mesh>,
    pub shaders: IdTable<Shader>,
    /// Playback-only provenance after parameters-only acceptance strips source and hash.
    pub(crate) withheld_shaders: std::collections::BTreeSet<Id>,
    pub materials: IdTable<Material>,
    /// /11: empty below /11.
    pub multimeshes: IdTable<Multimesh>,
    /// /12 (render-stream.md "Particles"): empty below /12.
    pub particles: IdTable<Particles>,
    /// /16 (render-stream.md "Non-root viewports"): empty below /16. Receivers ignore it so far.
    pub viewports: IdTable<ViewportSurface>,
    /// `canvas2d`: the known global shader parameters, ascending by name. Empty without the grant.
    pub globals: Vec<Param>,
    /// `canvas2d`: `Some` after every transaction of a granted stream, and never without the grant.
    pub root_view: Option<RootView>,
    pub skeletons: IdTable<Skeleton>,
    pub lights: IdTable<Light>,
}

impl ResolvedState {
    pub fn empty(version: u8) -> Self {
        ResolvedState {
            version,
            seq: 0,
            frame: 0,
            encoding: Encoding::Full,
            status: TxStatus::Ok,
            failures: Vec::new(),
            unsupported: Vec::new(),
            unknown_items: None,
            shader_time: None,
            default_texture_filter: Filter::Nearest,
            default_texture_repeat: Repeat::Disabled,
            canvases: IdTable::new(),
            items: IdTable::new(),
            textures: IdTable::new(),
            meshes: IdTable::new(),
            shaders: IdTable::new(),
            withheld_shaders: Default::default(),
            materials: IdTable::new(),
            multimeshes: IdTable::new(),
            particles: IdTable::new(),
            viewports: IdTable::new(),
            globals: Vec::new(),
            root_view: None,
            skeletons: IdTable::new(),
            lights: IdTable::new(),
        }
    }
}

/// What the last accepted transaction changed, for consumers that work in O(changed) (D29): the
/// applier re-lowers only `items_commands`, re-walks only what an upsert or removal touched, and
/// moves item rows for the rest. Ids are ascending in every list. For a full transaction every
/// entry it carries counts as upserted, and `*_removed` lists every id of the previous state it
/// omitted.
#[derive(Clone, PartialEq, Eq, Debug, Default)]
pub struct TxDelta {
    pub seq: i64,
    pub full: bool,
    pub canvases_upserted: Vec<Id>,
    pub canvases_removed: Vec<Id>,
    pub items_upserted: Vec<Id>,
    pub items_removed: Vec<Id>,
    /// Upserted items whose transaction carried a non-null `commands` (a new item or a changed
    /// `content_version`, or any item of a full transaction).
    pub items_commands: Vec<Id>,
    pub textures_upserted: Vec<Id>,
    pub textures_removed: Vec<Id>,
    pub meshes_upserted: Vec<Id>,
    pub meshes_removed: Vec<Id>,
    pub shaders_upserted: Vec<Id>,
    pub shaders_removed: Vec<Id>,
    pub materials_upserted: Vec<Id>,
    pub materials_removed: Vec<Id>,
    /// /11: multimesh entries the transaction carried (each counts as upserted) and removed.
    pub multimeshes_upserted: Vec<Id>,
    pub multimeshes_removed: Vec<Id>,
    pub skeletons_upserted: Vec<Id>,
    pub skeletons_removed: Vec<Id>,
    pub lights_upserted: Vec<Id>,
    pub lights_removed: Vec<Id>,
    /// /12: particles entries the transaction carried (each counts as upserted) and removed.
    pub particles_upserted: Vec<Id>,
    pub particles_removed: Vec<Id>,
    /// `default_texture_filter` or `default_texture_repeat` differs from the previous state's.
    pub defaults_changed: bool,
}

impl TxDelta {
    pub fn clear(&mut self) {
        *self = TxDelta::default();
    }

    /// G7q (credit window 2): folds a later transaction's delta into this one, so one apply of
    /// the later resolved state does what applying both in sequence would. Every list becomes
    /// the ascending union. An id both removed and upserted (removed by one transaction and
    /// re-created by a later one, or the reverse) stays in both: the applier removes first and
    /// then upserts only what the resolved state still holds, which is the sequential result.
    pub fn merge(&mut self, later: &TxDelta) {
        fn union(a: &mut Vec<Id>, b: &[Id]) {
            if b.is_empty() {
                return;
            }
            let mut out: Vec<Id> = Vec::with_capacity(a.len() + b.len());
            let (mut i, mut j) = (0, 0);
            while i < a.len() || j < b.len() {
                let next = if j >= b.len() || (i < a.len() && a[i] <= b[j]) {
                    let v = a[i];
                    i += 1;
                    if j < b.len() && b[j] == v {
                        j += 1;
                    }
                    v
                } else {
                    let v = b[j];
                    j += 1;
                    v
                };
                out.push(next);
            }
            *a = out;
        }
        self.seq = later.seq;
        self.full |= later.full;
        union(&mut self.canvases_upserted, &later.canvases_upserted);
        union(&mut self.canvases_removed, &later.canvases_removed);
        union(&mut self.items_upserted, &later.items_upserted);
        union(&mut self.items_removed, &later.items_removed);
        union(&mut self.items_commands, &later.items_commands);
        union(&mut self.textures_upserted, &later.textures_upserted);
        union(&mut self.textures_removed, &later.textures_removed);
        union(&mut self.meshes_upserted, &later.meshes_upserted);
        union(&mut self.meshes_removed, &later.meshes_removed);
        union(&mut self.shaders_upserted, &later.shaders_upserted);
        union(&mut self.shaders_removed, &later.shaders_removed);
        union(&mut self.materials_upserted, &later.materials_upserted);
        union(&mut self.materials_removed, &later.materials_removed);
        union(&mut self.multimeshes_upserted, &later.multimeshes_upserted);
        union(&mut self.multimeshes_removed, &later.multimeshes_removed);
        union(&mut self.skeletons_upserted, &later.skeletons_upserted);
        union(&mut self.skeletons_removed, &later.skeletons_removed);
        union(&mut self.lights_upserted, &later.lights_upserted);
        union(&mut self.lights_removed, &later.lights_removed);
        union(&mut self.particles_upserted, &later.particles_upserted);
        union(&mut self.particles_removed, &later.particles_removed);
        self.defaults_changed |= later.defaults_changed;
    }
}

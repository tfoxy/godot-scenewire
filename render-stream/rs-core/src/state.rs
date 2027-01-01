//! The resolved render-stream state, as `render-stream-2.ts`'s `ResolvedState` and
//! `ResolvedTransaction.state` hold it ("Decoded and resolved forms").
//!
//! This module is the contract between the decoder (`wire`, `meta`, `validate`) and its consumers
//! (`canon` for the cross-checks, `apply` for D7's applier). The decoder fills it; nothing else
//! writes it. Every float is the wire's float32 (or float64 for params) exactly; every list keeps
//! the wire's order; maps are keyed by wire id, so iteration is ascending id order, which is the
//! order the resolved form lists entries in.

pub use crate::idtable::IdTable;
use std::collections::BTreeSet;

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
    astc4096_size, CanvasTexture, ImageShape, PendingVariants, Texture, TextureKind, TextureVariant,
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
    /// Resource tables read by movement's content-rectangle lowering.
    pub(crate) fn movement_resources_changed(&self) -> bool {
        self.defaults_changed
            || [
                &self.textures_upserted,
                &self.textures_removed,
                &self.meshes_upserted,
                &self.meshes_removed,
                &self.multimeshes_upserted,
                &self.multimeshes_removed,
                &self.skeletons_upserted,
                &self.skeletons_removed,
                &self.particles_upserted,
                &self.particles_removed,
            ]
            .iter()
            .any(|ids| !ids.is_empty())
    }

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
            #[cfg(test)]
            merge_work(out.len());
            *a = out;
        }
        self.merge_facts(later);
        for (a, b) in self.lists_mut().into_iter().zip(later.lists()) {
            union(a, b);
        }
    }

    /// The part of a merge that is not a list.
    fn merge_facts(&mut self, later: &TxDelta) {
        self.seq = later.seq;
        self.full |= later.full;
        self.defaults_changed |= later.defaults_changed;
    }

    fn lists(&self) -> [&Vec<Id>; DELTA_LISTS] {
        // Every field is named, so a new list cannot be left out of a merge.
        let TxDelta {
            seq: _,
            full: _,
            canvases_upserted,
            canvases_removed,
            items_upserted,
            items_removed,
            items_commands,
            textures_upserted,
            textures_removed,
            meshes_upserted,
            meshes_removed,
            shaders_upserted,
            shaders_removed,
            materials_upserted,
            materials_removed,
            multimeshes_upserted,
            multimeshes_removed,
            skeletons_upserted,
            skeletons_removed,
            lights_upserted,
            lights_removed,
            particles_upserted,
            particles_removed,
            defaults_changed: _,
        } = self;
        [
            canvases_upserted,
            canvases_removed,
            items_upserted,
            items_removed,
            items_commands,
            textures_upserted,
            textures_removed,
            meshes_upserted,
            meshes_removed,
            shaders_upserted,
            shaders_removed,
            materials_upserted,
            materials_removed,
            multimeshes_upserted,
            multimeshes_removed,
            skeletons_upserted,
            skeletons_removed,
            lights_upserted,
            lights_removed,
            particles_upserted,
            particles_removed,
        ]
    }

    /// [`Self::lists`], in the same order.
    fn lists_mut(&mut self) -> [&mut Vec<Id>; DELTA_LISTS] {
        [
            &mut self.canvases_upserted,
            &mut self.canvases_removed,
            &mut self.items_upserted,
            &mut self.items_removed,
            &mut self.items_commands,
            &mut self.textures_upserted,
            &mut self.textures_removed,
            &mut self.meshes_upserted,
            &mut self.meshes_removed,
            &mut self.shaders_upserted,
            &mut self.shaders_removed,
            &mut self.materials_upserted,
            &mut self.materials_removed,
            &mut self.multimeshes_upserted,
            &mut self.multimeshes_removed,
            &mut self.skeletons_upserted,
            &mut self.skeletons_removed,
            &mut self.lights_upserted,
            &mut self.lights_removed,
            &mut self.particles_upserted,
            &mut self.particles_removed,
        ]
    }
}

const DELTA_LISTS: usize = 21;

// Ids that merges have read or written (tests: the work of a merge, not its time).
#[cfg(test)]
thread_local!(pub(crate) static MERGE_WORK: std::cell::Cell<usize> = const { std::cell::Cell::new(0) });

#[cfg(test)]
fn merge_work(ids: usize) {
    MERGE_WORK.with(|w| w.set(w.get() + ids));
}

/// A delta held while later ones fold into it, each at a cost of its own size however many came
/// before. [`Self::take`] gives what [`TxDelta::merge`] of all of them would.
pub struct HeldDelta {
    /// The first delta. Once a second one arrives its lists move into `sets`.
    delta: TxDelta,
    sets: Option<Box<[BTreeSet<Id>; DELTA_LISTS]>>,
}

impl HeldDelta {
    pub fn new(first: TxDelta) -> HeldDelta {
        HeldDelta {
            delta: first,
            sets: None,
        }
    }

    pub fn merge(&mut self, later: &TxDelta) {
        let delta = &mut self.delta;
        delta.merge_facts(later);
        let sets = self.sets.get_or_insert_with(|| {
            Box::new(delta.lists_mut().map(|list| {
                #[cfg(test)]
                merge_work(list.len());
                std::mem::take(list).into_iter().collect()
            }))
        });
        for (set, list) in sets.iter_mut().zip(later.lists()) {
            #[cfg(test)]
            merge_work(list.len());
            set.extend(list.iter().copied());
        }
    }

    #[cfg(test)]
    pub(crate) fn items_upserted(&self) -> Vec<Id> {
        match &self.sets {
            Some(sets) => sets[2].iter().copied().collect(),
            None => self.delta.items_upserted.clone(),
        }
    }

    pub fn take(mut self) -> TxDelta {
        if let Some(sets) = self.sets {
            for (list, set) in self.delta.lists_mut().into_iter().zip(*sets) {
                *list = set.into_iter().collect();
            }
        }
        self.delta
    }
}

#[cfg(test)]
mod held_delta_tests {
    use super::*;

    /// A delta whose every list is ascending and differs from the others and between calls.
    fn delta(seq: i64) -> TxDelta {
        let mut d = TxDelta {
            seq,
            full: seq == 3,
            defaults_changed: seq == 5,
            ..TxDelta::default()
        };
        for (i, list) in d.lists_mut().into_iter().enumerate() {
            // Some lists are empty in some deltas, and ids repeat across deltas.
            let count = (seq as usize + i) % 4;
            let first = (seq as usize * 7 + i * 3) % 11;
            *list = (0..count).map(|k| (first + k * 2) as Id).collect();
        }
        d
    }

    #[test]
    fn a_held_delta_is_the_merge_of_all_of_them() {
        let mut merged = delta(1);
        assert_eq!(HeldDelta::new(delta(1)).take(), merged);
        let mut held = HeldDelta::new(delta(1));
        for seq in 2..40 {
            merged.merge(&delta(seq));
            held.merge(&delta(seq));
            let mut copy = HeldDelta::new(delta(1));
            (2..=seq).for_each(|s| copy.merge(&delta(s)));
            assert_eq!(copy.take(), merged, "after {seq}");
        }
        assert!(merged.full && merged.defaults_changed);
        assert_eq!(held.take(), merged);
    }
}

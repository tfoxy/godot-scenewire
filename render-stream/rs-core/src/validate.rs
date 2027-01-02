//! The incremental recording validator (`createRecordingValidator` in `render-stream-2.ts`), with
//! the resolve engine (`applyTransaction`) and the resolved-state invariants
//! (`checkResolvedInvariants`, `checkPatchRules`, the version/resource/id-reuse sweeps) made
//! delta-driven:
//!
//! * a patch mutates the retained [`ResolvedState`] in place, logging every replaced entry, so a
//!   failed `accept` rolls back exactly and leaves the state as it was;
//! * every invariant the TypeScript re-checks over the whole state each transaction is answered
//!   here from maintained indexes (claims per container, reverse references from commands, canvas
//!   textures, materials and shaders, draw-index tie groups, per-item derived unsupported entries,
//!   root and stacking counts, max ids), touching only what the transaction changed. Previous state
//!   was valid, so a violation can only involve a changed entry; each check enumerates exactly
//!   those, and reports the violator the TypeScript would report first (lowest id).
//!
//! A full transaction rebuilds the state and the indexes from its own entries (it carries them
//! all), which is O(transaction), as is everything a patch costs.
//!
//! # Deviations from the TypeScript decoder
//!
//! The first error's code is the TypeScript's for every input either accepts; these inputs, none
//! of which a capture emits, are judged differently:
//!
//! * an id outside `0..=u32::MAX` (state.rs's `Id`), or any integer outside `i64`, fails the
//!   integer check of the field it appears in (`meta-schema`, or that field's self-coded code),
//!   where the TypeScript accepts any integral double (a negative item id, say) and may report a
//!   later, semantic code or nothing;
//! * a string state.rs holds (a failure detail, an unsupported op or command name, a texture
//!   format, a param or default-texture name) carrying a lone `\udxxx` escape fails that field's
//!   check; the TypeScript accepts it;
//! * `trailing-bytes` is reported by the `accept` after the end record, not by the end record's
//!   own (it cannot know that more follows); a whole-recording run reports the same first code;
//! * error details (the text after the code) are this crate's own, naming the lowest-id violator.
//!
//! After a failed `accept` nothing has changed (the TypeScript validator may already have advanced
//! its last-seen tables; it is never fed again after an error).

use crate::item_meta;
use crate::meta::{
    self, CmdMeta, DecodeBufs, Decoded, EndMeta, Op, ResourceHint, ResourceMeta, Session, TxMeta,
};
use crate::payload::{self, PayloadKind};
use crate::prof;
use crate::state::*;
use crate::wire::{self, F32s, F64s, I32s, MAGIC_LEN};
use std::collections::{BTreeSet, HashMap};
use std::hash::{BuildHasherDefault, Hasher};

pub use crate::item_meta::{ItemMetaAsk, ItemMetaRecord, ItemMetaRequest, ItemMetaTable};
pub use crate::wire::Error;

mod accept;
mod apply_tx;
mod eq;
mod invariants;
mod lift;
mod post_checks;
mod pre_checks;
mod tables;

use eq::*;
use lift::*;
pub(crate) use eq::blank_item;

/// D31: who computes each record's SHA-256.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum DigestPolicy {
    /// `accept` hashes every accepted record.
    Inline,
    /// `accept` records `None`; the caller fills digests later with `set_record_digest`.
    Deferred,
    /// PH2: `accept` records `None` and nobody fills it: a live client that never reads a record
    /// digest (`@scenewire/render-stream-client`). Every check is unchanged: the resource
    /// payload hash (`resource-hash`, still SHA-256: it is compared with the host's), seq/base
    /// rules, W11t's checksum and /13's `predict-check`. The dynamic mesh body and multimesh
    /// buffer digests stay too, as state identity (no-op detection, `mesh-version`,
    /// `multimesh-version`), but as a cheaper 256-bit identity than SHA-256 (`fast_identity`):
    /// they are only compared with each other.
    Never,
}

#[derive(Clone, PartialEq, Eq, Debug)]
pub struct Options {
    /// Protocol requested by the adapter. Only the current version is accepted.
    pub version: u8,
    pub digest: DigestPolicy,
    /// Verify a resource record's payload against its declared hash (`resource-hash`). `false` is
    /// the `skip-payload-hash` sabotage only.
    pub verify_payload_hashes: bool,
    /// /11 sabotage `early-prune`: prune C to the base state's
    /// names when a transaction arrives, before resolving and checking it. `false` always, except
    /// in the sabotage.
    pub early_prune: bool,
    /// /13 decoder sabotage `no-predict-reset`: a full does not
    /// reset the prediction history (it is un-predicted against H1 and H2 like a patch). `false`
    /// always, except in the sabotage.
    pub no_predict_reset: bool,
    /// TAG1 (/13 only): what the stream's viewer asked for.
    /// `Unknown` (the default: a recording) accepts and validates `item_meta` records; `NotAsked`
    /// refuses them (`item-meta-unexpected`); `Asked` checks each grant against the request.
    pub item_meta: ItemMetaAsk,
    /// Offered canvas2d version (zero for no offer). Recordings and tools default to
    /// None to accept either version. A host may always omit the grant.
    pub canvas2d: Option<u8>,
}

impl Options {
    pub fn new(version: u8) -> Options {
        Options {
            version,
            digest: DigestPolicy::Inline,
            verify_payload_hashes: true,
            early_prune: false,
            no_predict_reset: false,
            item_meta: ItemMetaAsk::Unknown,
            canvas2d: None,
        }
    }
}

/// What an accepted record was. After `Transaction` at /11, [`Validator::pruned`] and
/// [`Validator::released`] name the hashes the transaction dropped, and
/// [`Validator::dynamic_bodies`] locates its dynamic mesh bodies in the record.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Accepted {
    Resource { hash: Hash },
    Transaction,
    End,
    /// TAG1: an `item_meta` record, held ([`Validator::item_meta_pending`]) until the transaction
    /// it describes is accepted, which then updates [`Validator::item_meta`]. Nothing to apply.
    ItemMeta,
    Tween,
    /// /22 events, awaiting their associated transaction.
    Flipbook,
    /// /15: a `resource_hint` for `hash`, now in [`Validator::hints`] ([`Validator::hint`] reads
    /// it). Advisory: nothing to apply.
    ResourceHint { hash: Hash },
    /// /15: a `resource_unhint` for `hash`, now gone from [`Validator::hints`]. Nothing to apply.
    ResourceUnhint { hash: Hash },
    LoadingPreview { hash: Hash },
    /// An `input_echo_ready` record for `run` ([`Validator::input_echo_ready`] reads it).
    /// Standalone and advisory: nothing to apply, nothing to acknowledge.
    InputEchoReady { run: i64 },
    /// An associated `input_echo` record, awaiting its transaction, which then exposes it as
    /// [`Validator::input_echo`].
    InputEcho,
}

// ------------------------------------------------------------------------------------- id hashing

#[derive(Default, Clone, Copy)]
pub struct IdHasher(u64);

impl Hasher for IdHasher {
    #[inline]
    fn finish(&self) -> u64 {
        self.0
    }
    #[inline]
    fn write(&mut self, bytes: &[u8]) {
        for &b in bytes {
            self.0 = (self.0.rotate_left(5) ^ b as u64).wrapping_mul(0x51_7c_c1_b7_27_22_0a_95);
        }
    }
    #[inline]
    fn write_u32(&mut self, i: u32) {
        self.0 = (self.0.rotate_left(5) ^ i as u64).wrapping_mul(0x9E37_79B9_7F4A_7C15);
    }
    #[inline]
    fn write_u64(&mut self, i: u64) {
        self.0 = (self.0.rotate_left(5) ^ i).wrapping_mul(0x9E37_79B9_7F4A_7C15);
    }
    #[inline]
    fn write_i64(&mut self, i: i64) {
        self.write_u64(i as u64);
    }
}

type FastMap<K, V> = HashMap<K, V, BuildHasherDefault<IdHasher>>;

// ------------------------------------------------------------------------------------- indexes

/// A container key: canvas `id` or item `id | 1 << 32`.
type PKey = u64;

#[inline]
fn pkey(p: &Parent) -> PKey {
    match p.kind {
        ParentKind::Canvas => p.id as u64,
        ParentKind::Item => p.id as u64 | 1 << 32,
    }
}
#[inline]
fn canvas_key(id: Id) -> PKey {
    id as u64
}
#[inline]
fn item_key(id: Id) -> PKey {
    id as u64 | 1 << 32
}

/// `RS_METHOD_FOR_OP`: the RenderingServer method a tex-bearing op names in a derived entry.
const RS_METHODS: &[&str] = &[
    "canvas_item_add_texture_rect",
    "canvas_item_add_texture_rect_region",
    "canvas_item_add_msdf_texture_rect_region",
    "canvas_item_add_primitive",
    "canvas_item_add_polygon",
    "canvas_item_add_triangle_array",
    "canvas_item_add_nine_patch",
    "canvas_item_add_mesh",
    // /11 (PM1): `add_multimesh`'s `tex` follows the texture rules of every op with a `tex`.
    "canvas_item_add_multimesh",
    // /12 (PM5): `add_particles`' `tex` likewise.
    "canvas_item_add_particles",
];

fn rs_method(cmd: &Command) -> Option<u8> {
    Some(match cmd {
        Command::TextureRect { .. } => 0,
        Command::TextureRectRegion { .. } => 1,
        Command::MsdfTextureRectRegion { .. } => 2,
        Command::Primitive { .. } => 3,
        Command::Polygon { .. } => 4,
        Command::TriangleArray { .. } => 5,
        Command::NinePatch { .. } => 6,
        Command::Mesh { .. } => 7,
        Command::Multimesh { .. } => 8,
        Command::Particles { .. } => 9,
        _ => return None,
    })
}

#[derive(Clone, Debug)]
struct TexIdx {
    status: EntryStatus,
    diffuse: Option<Id>,
    /// /16: a proxy entry's `target` (render-stream.md "Non-root viewports").
    target: Option<Id>,
    /// `canvas2d`: a canvas texture's normal and specular maps.
    maps: [Option<Id>; 2],
    /// The texture makes a tex-bearing command derive `unsupported-texture` (it is unsupported, or
    /// a canvas texture whose diffuse is).
    u: bool,
}

#[derive(Clone, Debug)]
struct MatIdx {
    shader: Option<Id>,
    texs: Vec<Id>,
    /// An item whose effective material this is derives `unsupported-material`.
    unsup: bool,
}

#[derive(Clone, Debug, Default)]
struct ItemIdx {
    parent: Option<PKey>,
    draw_index: i64,
    drawing: bool,
    material: Option<Id>,
    upm: bool,
    /// Distinct (tex, RS method) pairs of the item's tex-bearing commands, sorted.
    tex_refs: Vec<(Id, u8)>,
    /// Distinct texture ids of those, sorted.
    tex_ids: Vec<Id>,
    /// Distinct mesh ids of the item's add_mesh commands, sorted.
    meshes: Vec<Id>,
    /// Distinct unsupported command (name, reason) pairs: (first command index, derived reason).
    ops: Vec<(u32, &'static str)>,
    /// Derived `unsupported-texture` methods, sorted.
    tex_unsup: Vec<u8>,
    mesh_unsup: bool,
    /// /11: distinct multimesh ids of the item's add_multimesh commands, sorted.
    mms: Vec<Id>,
    /// /11: an add_multimesh names an `unsupported` multimesh (`unsupported-multimesh`).
    mm_unsup: bool,
    /// /12: distinct particles ids of the item's add_particles commands, sorted.
    pts: Vec<Id>,
    /// /12: an add_particles names an `unsupported` emitter (`unsupported-particles`).
    pt_unsup: bool,
    eff: Option<Id>,
    mat_unsup: bool,
}

#[derive(Default)]
struct Index {
    tex: FastMap<Id, TexIdx>,
    mesh: FastMap<Id, EntryStatus>,
    /// /11: each resolved multimesh's status.
    mm: FastMap<Id, EntryStatus>,
    /// /12: each resolved particles entry's status.
    pt: FastMap<Id, EntryStatus>,
    shader_texs: FastMap<Id, Vec<Id>>,
    mat: FastMap<Id, MatIdx>,
    canvas: FastMap<Id, (bool, bool, (i64, i64))>,
    item: FastMap<Id, ItemIdx>,
    claims: BTreeSet<(PKey, Id)>,
    tex_users: BTreeSet<(Id, Id)>,
    mesh_users: BTreeSet<(Id, Id)>,
    /// /11: (multimesh, item) for every add_multimesh.
    mm_users: BTreeSet<(Id, Id)>,
    /// /12: (particles, item) for every add_particles.
    pt_users: BTreeSet<(Id, Id)>,
    mat_users: BTreeSet<(Id, Id)>,
    eff_users: BTreeSet<(Id, Id)>,
    diffuse_users: BTreeSet<(Id, Id)>,
    /// /16: (target, proxy) for every proxy entry with a non-null `target`.
    proxy_users: BTreeSet<(Id, Id)>,
    /// `canvas2d`: (map, canvas texture) for every non-null map.
    map_users: BTreeSet<(Id, Id)>,
    shader_users: BTreeSet<(Id, Id)>,
    mat_tex_users: BTreeSet<(Id, Id)>,
    shader_tex_users: BTreeSet<(Id, Id)>,
    groups: FastMap<(PKey, i64), BTreeSet<Id>>,
    tie_groups: usize,
    root_count: usize,
    stack_groups: FastMap<(i64, i64), u32>,
    stack_ties: usize,
    n_ops: usize,
    n_tex_unsup: usize,
    n_mesh_unsup: usize,
    n_mm_unsup: usize,
    n_pt_unsup: usize,
    n_mat_unsup: usize,
    /// Containers whose claim set changed in the last reindex.
    touched: Vec<PKey>,
    /// After a rejected item change, retain the effective-material walk for moved items.
    /// The rollback path can leave an inherited material to be recomputed on its next update.
    recheck_moved_eff: bool,
}

fn users<'a, K: Copy + Ord>(set: &'a BTreeSet<(K, Id)>, k: K) -> impl Iterator<Item = Id> + 'a {
    set.range((k, 0)..=(k, Id::MAX)).map(|&(_, u)| u)
}

fn sorted_dedup<T: Ord>(v: &mut Vec<T>) {
    v.sort_unstable();
    v.dedup();
}

/// One committed transaction's motion facts from its undo log (`crate::motion`): a full
/// transaction is all new, a patch is measured entry by entry against the resolved state.
#[allow(clippy::too_many_arguments)]
fn measure_motion(
    m: &mut crate::motion::TxMotion,
    geometry: &mut Vec<(Id, Vec<Hash>, bool)>,
    frames: &mut crate::motion::MeshFrames,
    p: &crate::motion::MotionParams,
    st: &ResolvedState,
    undo: &[Undo],
    delta: &TxDelta,
    idx: &Index,
) {
    use crate::motion::{self, Change};
    m.clear();
    geometry.clear();
    if delta.full {
        m.changes = Change::FULL;
        frames.clear();
        return;
    }
    frames.retain(st);
    if delta.defaults_changed {
        m.changes |= Change::RESOURCE;
    }
    for u in undo {
        match u {
            Undo::Item(id, prev, moved) => {
                motion::item(m, p, st, prev.as_ref(), st.items.get(id), !*moved)
            }
            Undo::Canvas(id, prev) => {
                motion::canvas(m, p, st, prev.as_ref(), st.canvases.get(id))
            }
            Undo::Mesh(id, prev) => {
                let new = st.meshes.get(id);
                match (prev.as_ref(), new) {
                    // Created anew (or freed) under this id: a reused id inherits no frames.
                    (Some(o), Some(n)) if o.origin == n.origin && o.status == n.status => {
                        if o.surfaces != n.surfaces {
                            motion::mesh_bounds(m, p, st, o, n, users(&idx.mesh_users, *id));
                        }
                    }
                    _ => frames.forget(*id),
                }
                if motion::mesh(m, prev.as_ref(), new) {
                    let hashes = |me: Option<&Mesh>| -> Vec<Hash> {
                        me.iter().flat_map(|me| &me.surfaces).filter_map(|s| s.hash).collect()
                    };
                    let old = hashes(prev.as_ref());
                    let frame = frames.swap(*id, &old, &hashes(new));
                    geometry.push((*id, old, frame));
                }
            }
            Undo::Multimesh(id, prev) => {
                motion::multimesh(m, prev.as_ref(), st.multimeshes.get(id))
            }
            Undo::Particles(id, prev) => motion::particles(
                m,
                p,
                st,
                prev.as_ref(),
                st.particles.get(id),
                users(&idx.pt_users, *id),
            ),
            Undo::Texture(..)
            | Undo::Shader(..)
            | Undo::Material(..)
            | Undo::Skeleton(..)
            | Undo::Light(..)
            | Undo::Canvas2d(..) => {
                m.changes |= Change::RESOURCE
            }
            Undo::Viewport(id, prev) => motion::viewport(m, prev.as_ref(), st.viewports.get(id)),
        }
    }
}

impl Index {
    fn group_add(&mut self, p: PKey, di: i64, id: Id) {
        let g = self.groups.entry((p, di)).or_default();
        if g.insert(id) && g.len() == 2 {
            self.tie_groups += 1;
        }
    }
    fn group_remove(&mut self, p: PKey, di: i64, id: Id) {
        if let Some(g) = self.groups.get_mut(&(p, di)) {
            if g.remove(&id) {
                if g.len() == 1 {
                    self.tie_groups -= 1;
                }
                if g.is_empty() {
                    self.groups.remove(&(p, di));
                }
            }
        }
    }
    fn stack_add(&mut self, k: (i64, i64)) {
        let n = self.stack_groups.entry(k).or_insert(0);
        *n += 1;
        if *n == 2 {
            self.stack_ties += 1;
        }
    }
    fn stack_remove(&mut self, k: (i64, i64)) {
        if let Some(n) = self.stack_groups.get_mut(&k) {
            *n -= 1;
            if *n == 1 {
                self.stack_ties -= 1;
            }
            if *n == 0 {
                self.stack_groups.remove(&k);
            }
        }
    }
    /// The item is the smallest drawing id of a draw-index tie group (invariant 9).
    fn is_tie_item(&self, id: Id) -> bool {
        let Some(e) = self.item.get(&id) else {
            return false;
        };
        let Some(p) = e.parent else { return false };
        if !e.drawing {
            return false;
        }
        self.groups
            .get(&(p, e.draw_index))
            .is_some_and(|g| g.len() >= 2 && g.first() == Some(&id))
    }
}

/// The ids a transaction touched, to reindex (and, on failure, to reindex back).
#[derive(Default)]
struct Dirty {
    canvases: Vec<Id>,
    /// (id, whether the item's commands were replaced)
    items: Vec<(Id, bool)>,
    /// Replaced items whose validation fields and commands are unchanged. Include them
    /// in the original parent walk on error, to preserve the reported cycle's entry point.
    moved_items: Vec<Id>,
    textures: Vec<Id>,
    meshes: Vec<Id>,
    shaders: Vec<Id>,
    materials: Vec<Id>,
    multimeshes: Vec<Id>,
    particles: Vec<Id>,
}

impl Dirty {
    fn clear(&mut self) {
        self.canvases.clear();
        self.items.clear();
        self.moved_items.clear();
        self.textures.clear();
        self.meshes.clear();
        self.shaders.clear();
        self.materials.clear();
        self.multimeshes.clear();
        self.particles.clear();
    }
}

/// Ids a transaction removed (a patch's removed lists, or a full transaction's dropped ids).
#[derive(Default)]
struct Removed {
    canvases: Vec<Id>,
    items: Vec<Id>,
    textures: Vec<Id>,
    meshes: Vec<Id>,
    shaders: Vec<Id>,
    materials: Vec<Id>,
    multimeshes: Vec<Id>,
    particles: Vec<Id>,
    /// /16.
    viewports: Vec<Id>,
    skeletons: Vec<Id>,
    lights: Vec<Id>,
}

impl Removed {
    fn clear(&mut self) {
        self.canvases.clear();
        self.items.clear();
        self.textures.clear();
        self.meshes.clear();
        self.shaders.clear();
        self.materials.clear();
        self.multimeshes.clear();
        self.particles.clear();
        self.viewports.clear();
        self.skeletons.clear();
        self.lights.clear();
    }
}

enum Undo {
    Canvas(Id, Option<Canvas>),
    /// The previous item, and whether its commands moved into the new entry.
    Item(Id, Option<Item>, bool),
    Texture(Id, Option<Texture>),
    Mesh(Id, Option<Mesh>),
    Shader(Id, Option<Shader>),
    Material(Id, Option<Material>),
    Multimesh(Id, Option<Multimesh>),
    Particles(Id, Option<Particles>),
    /// /16.
    Viewport(Id, Option<ViewportSurface>),
    Skeleton(Id, Option<Skeleton>),
    Light(Id, Option<Light>),
    /// `canvas2d`: the previous root view, and the previous globals when they changed.
    Canvas2d(Option<RootView>, Option<Vec<Param>>),
}

/// A resource payload's decoded shape, for `resource-payload`.
#[derive(Clone, Debug)]
enum Carried {
    Opacity { width: u32, height: u32, len: i64 },
    Texture {
        format: String,
        width: i64,
        height: i64,
        mipmaps: bool,
        len: i64,
    },
    Mesh {
        primitive: Primitive,
        format: i64,
        vertex_count: i64,
        index_count: i64,
        len: i64,
    },
    Shader {
        len: i64,
    },
    /// /9: a `render-stream-texture/ktx2` payload (a delivery variant).
    Ktx2 {
        shape: payload::Ktx2Payload,
        len: i64,
    },
}

impl Carried {
    fn len(&self) -> i64 {
        match self {
            Carried::Opacity { len, .. }
            | Carried::Texture { len, .. }
            | Carried::Mesh { len, .. }
            | Carried::Shader { len }
            | Carried::Ktx2 { len, .. } => *len,
        }
    }
}

/// /11: how often the resolved state names a hash: `all`
/// counts names(S), `required` the non-variant names with `payload_bytes <= inline_max_bytes`.
#[derive(Clone, Copy, Default, Debug)]
struct NameRc {
    all: i64,
    required: i64,
    /// How many ok images name this hash as their decoded payload.
    preview_images: i64,
}

/// One /11 dynamic mesh surface's body in the last accepted transaction record: bytes
/// `start..start + len` of the record `accept` was given (inside its `mesh_u8` block).
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct BodyRef {
    pub mesh: Id,
    pub surface: u32,
    pub start: usize,
    pub len: usize,
}

/// Calls `f(hash, required, decoded_image)` for each name an ok image contributes to names(S).
fn texture_names(t: &Texture, inline_max: i64, f: &mut impl FnMut(Hash, bool, bool)) {
    if t.kind != TextureKind::Image || t.status != EntryStatus::Ok {
        return;
    }
    if let Some(h) = t.hash {
        f(h, t.payload_bytes <= inline_max, true);
    }
    for v in &t.variants {
        f(v.hash, false, false);
        if let Some((hash, _)) = v.opacity {
            f(hash, false, false);
        }
    }
}

/// An `ok` mesh's static surfaces (a dynamic surface has no hash and no name).
fn mesh_names(m: &Mesh, inline_max: i64, f: &mut impl FnMut(Hash, bool)) {
    if m.status != EntryStatus::Ok {
        return;
    }
    for s in &m.surfaces {
        if let Some(h) = s.hash {
            f(h, s.payload_bytes <= inline_max);
        }
    }
}

/// An `ok` shader whose source is `payload`.
fn shader_names(s: &Shader, inline_max: i64, f: &mut impl FnMut(Hash, bool)) {
    if s.status != EntryStatus::Ok || s.source != Some(ShaderSource::Payload) {
        return;
    }
    if let Some(h) = s.hash {
        f(h, s.payload_bytes <= inline_max);
    }
}

/// names(S) in **table order**: textures by id (each texture's
/// `hash`, then its variants in list order), then meshes by id (static surfaces in order), then
/// shaders by id, each hash at its first occurrence. The records a /11 host sends before a target
/// T on a connection whose previous transaction was B are this list of T minus inline(B).
pub fn names_in_table_order(st: &ResolvedState) -> Vec<Hash> {
    let mut seen = std::collections::HashSet::new();
    let mut out = Vec::new();
    let mut add = |h: Hash, _: bool| {
        if seen.insert(h) {
            out.push(h);
        }
    };
    for t in st.textures.values() {
        texture_names(t, 0, &mut |hash, required, _| add(hash, required));
    }
    for m in st.meshes.values() {
        mesh_names(m, 0, &mut add);
    }
    for s in st.shaders.values() {
        shader_names(s, 0, &mut add);
    }
    out
}

/// /11 (PM1): one multimesh buffer in the last accepted transaction record: `floats` f32s
/// (`instances × stride`, little-endian) from byte `start` of the record `accept` was given
/// (inside its `mm_f32` block), for an entry with a non-null `buffer_f`.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct MmBufferRef {
    pub multimesh: Id,
    pub start: usize,
    pub floats: usize,
}

impl MmBufferRef {
    /// The buffer's bytes in `record` (the record given to `accept`).
    pub fn bytes<'r>(&self, record: &'r [u8]) -> &'r [u8] {
        &record[self.start..self.start + 4 * self.floats]
    }
}

/// The JSON fields of a multimesh entry other than its two offsets (rule 9's "any JSON value"),
/// for `multimesh-version`'s pre-resolve half.
fn mm_fields_equal(a: &Multimesh, b: &meta::MultimeshMeta) -> bool {
    a.origin == b.origin
        && a.status == b.status
        && a.reason == b.reason
        && a.mesh == b.mesh
        && a.format == b.format
        && a.colors == b.colors
        && a.custom == b.custom
        && a.instances == b.instances
        && a.visible == b.visible
}

fn mm_floats_equal(a: &Multimesh, b: &Multimesh) -> bool {
    let aabb = match (&a.custom_aabb, &b.custom_aabb) {
        (Some(x), Some(y)) => bits_eq(x, y),
        (None, None) => true,
        _ => false,
    };
    aabb && a.buffer_sha256 == b.buffer_sha256
}

/// /12: the JSON fields of a particles entry other than `f`,
/// for `particles-version`'s pre-resolve half.
fn pt_fields_equal(a: &Particles, b: &meta::ParticlesMeta) -> bool {
    a.origin == b.origin
        && a.status == b.status
        && a.reason == b.reason
        && a.mode == b.mode
        && a.emitting == b.emitting
        && a.amount == b.amount
        && a.one_shot == b.one_shot
        && a.fixed_fps == b.fixed_fps
        && a.interpolate == b.interpolate
        && a.fractional_delta == b.fractional_delta
        && a.local == b.local
        && a.draw_order == b.draw_order
        && a.transform_align == b.transform_align
        && a.trails == b.trails
        && a.trail_poses == b.trail_poses
        && a.seed == b.seed
        && a.restarts == b.restarts
        && a.emits == b.emits
        && a.process_requests == b.process_requests
        && a.process_material == b.process_material
        && a.draw_passes == b.draw_passes
        && a.subemitter == b.subemitter
}

/// /12: the floats' half (by bit pattern; `None` only on `freed`).
fn pt_floats_equal(a: &Particles, b: &Particles) -> bool {
    match (&a.floats, &b.floats) {
        (Some(x), Some(y)) => x.bits_eq(y),
        (None, None) => true,
        _ => false,
    }
}

fn same_shape(a: &MeshSurface, b: &MeshSurface) -> bool {
    a.primitive == b.primitive
        && a.format == b.format
        && a.vertex_count == b.vertex_count
        && a.index_count == b.index_count
}

// ------------------------------------------------------------------------------------- validator

pub struct Validator {
    opts: Options,
    /// W11c receiver sabotage `no-prune` ([`Validator::set_no_prune`]).
    no_prune: bool,
    /// [`Validator::set_general_parser`].
    general_parser: bool,
    /// PH2 sabotage `ph2-skip-body-digest` ([`Validator::set_skip_body_digests`]): a dynamic mesh
    /// body gets no digest, so a changed body resolves equal to the old one. It shows that the
    /// body digests are state identity, which [`DigestPolicy::Never`] must keep.
    skip_body_digests: bool,
    /// W11d: the transport skipped transactions since the last accepted one
    /// ([`Validator::transport_skip`]); cleared by the full transaction that ends it.
    skipping: bool,
    /// W11d: the transactions skipped so far (the seq gaps transport skips ended), which the end
    /// record's count includes.
    skipped_tx: i64,
    session: Session,
    rigid3d_world: Option<Box<crate::rigid3d::World>>,
    rigid3d_named: Option<Box<crate::rigid3d::materials::World>>,
    rigid3d_scene: Option<Box<crate::rigid3d::scene::World>>,
    preview: Option<meta::LoadingPreview>,
    preview_name_removals: u64,
    snap_declared: bool,
    // In parameters-only playback, state holds the code-free view between accepts.
    // Keep the original table for wire identity, inline retention and shader-time checks.
    wire_shaders: Option<IdTable<Shader>>,
    state: ResolvedState,
    delta: TxDelta,
    idx: Index,
    bytes_total: u64,
    max_record_bytes: u64,
    tx_count: i64,
    /// I1: accepted transactions that changed an item or a canvas ([`Validator::items_epoch`]).
    items_epoch: u64,
    full_count: i64,
    patch_count: i64,
    resource_records: i64,
    resource_bytes: i64,
    prev_seq: i64,
    prev_frame: Option<i64>,
    /// canvas, item, texture, mesh, shader, material
    max_id: [i64; 6],
    carried: HashMap<Hash, Carried>,
    /// P3-SP: the last accepted resource record's verified payload. Every caller takes it right
    /// after `accept` returns `Accepted::Resource` (into its own store), so the validator keeps one
    /// payload, not every inline payload of the stream (which grew with the session: every mesh
    /// pose of a game's animation).
    last_inline: Option<(Hash, Vec<u8>)>,
    last_texture: FastMap<Id, Texture>,
    last_mesh: FastMap<Id, Mesh>,
    last_shader: FastMap<Id, Shader>,
    last_material: FastMap<Id, Material>,
    /// /11: each multimesh's resolved entry the last time a transaction carried it.
    last_multimesh: FastMap<Id, Multimesh>,
    /// /12: each particles entry's resolved entry the last time a transaction carried it.
    last_particles: FastMap<Id, Particles>,
    end_seen: bool,
    digests: Vec<Option<Hash>>,
    // per-record scratch
    bufs: DecodeBufs,
    tx: TxMeta,
    undo: Vec<Undo>,
    /// Recycled item buffers (replaced entries, after commit).
    item_pool: Vec<Item>,
    /// PH2: recycled material buffers (replaced entries after commit, and unchanged rebuilds), so
    /// a material whose parameters change every transaction resolves without reallocating them.
    material_pool: Vec<Material>,
    old_defaults: (Filter, Repeat),
    /// P3-TM: the transaction's `shader_time` value, read in `apply`, committed with it.
    shader_time: Option<f64>,
    dirty: Dirty,
    removed: Removed,
    /// Per tx entry: it was absent from the previous state (canvases, items, textures, meshes,
    /// shaders, materials).
    was_new: [Vec<bool>; 6],
    // ---- /11 (render-stream.md "Resource record"); empty below /11.
    /// Reference counts of names(S) for the newest accepted state, updated from each delta.
    names: HashMap<Hash, NameRc>,
    /// The resource records accepted since the previous transaction (`resource-unnamed`).
    since_tx: Vec<Hash>,
    /// Scratch: the current transaction's change to `names`, from its undo log.
    names_delta: HashMap<Hash, NameRc>,
    /// The hashes the last transaction pruned out of C, ascending.
    pruned: Vec<Hash>,
    /// The hashes that left names(S) at the last transaction (so left C ∪ names(S)), ascending.
    released: Vec<Hash>,
    /// The last transaction's dynamic mesh bodies, in entry and surface order.
    bodies: Vec<BodyRef>,
    /// PM1: the last transaction's multimesh buffers, in entry order.
    mm_buffers: Vec<MmBufferRef>,
    /// PM1 rule 8: the session's `features.ops` lists `add_multimesh`.
    mm_op_declared: bool,
    /// PM5: the last transaction's `particle_emits`, in list order, with their floats.
    pt_emits: Vec<ParticleEmit>,
    /// render-stream.md "Session record": the session's `features.ops` lists `add_particles`.
    pt_op_declared: bool,
    /// `content-version-stable` (WB): the first patch item whose commands equal the base's under
    /// a moved `content_version`, found while resolving.
    cv_stable: Option<Id>,
    /// The motion facts of the last accepted transaction (`set_motion`), measured from its undo log
    /// at commit; `None` (the default) measures nothing.
    motion: Option<(crate::motion::MotionParams, crate::motion::TxMotion)>,
    /// With `motion`, the static meshes of the last accepted transaction whose payloads changed
    /// with their layout kept, and the surface hashes they replaced (`motion_geometry`).
    motion_geometry: Vec<(Id, Vec<Hash>, bool)>,
    /// With `motion`, the payload sets each static mesh showed recently (flipbook frames).
    motion_frames: crate::motion::MeshFrames,
    // ---- /13; unused below /13.
    /// The prediction history (H1, H2), advanced by each accepted transaction.
    history: crate::predict::History,
    pred_scratch: crate::predict::Scratch,
    /// The last accepted record is a /13 transaction whose /12 record
    /// ([`Validator::plain_record`]) the prediction history holds.
    plain_ok: bool,
    // ---- TAG1; empty unless the stream has item_meta records.
    /// The identity table as of the newest accepted transaction.
    item_meta: ItemMetaTable,
    /// The accepted `item_meta` record awaiting its transaction.
    item_meta_pending: Option<Box<ItemMetaRecord>>,
    tween_pending: Option<Box<crate::tweens::Record>>,
    tween_ready: Option<Box<crate::tweens::Record>>,
    /// render-stream.md "Input echo": the associated record awaiting its transaction, the one
    /// the last accepted transaction carried, and the last accepted ready record.
    input_echo_pending: Option<Box<crate::input_echo::Record>>,
    input_echo_tx: Option<Box<crate::input_echo::Record>>,
    input_echo_ready: Option<crate::input_echo::Ready>,
    tween_error: Option<Error>,
    tween_registry: crate::tweens::Registry,
    tween_time: Option<i64>,
    flipbooks: Option<Box<crate::flipbooks::Validation>>,
    // ---- /15 (render-stream.md "Resource hint and unhint records"); empty below /15.
    /// The hints in effect: hinted and not unhinted since.
    hints: HashMap<Hash, Box<ResourceHint>>,
    /// Hashes hinted since the last accepted transaction, which `hint-meta` checks against the
    /// whole resolved state at the next one (the entries it touches are checked against every
    /// hint).
    hints_fresh: Vec<Hash>,
    // ---- /16; unused below /16.
    /// The session's `viewports` is `on`.
    viewports_on: bool,
    /// The largest viewport id seen (`id-reused`).
    max_viewport_id: i64,
    /// Per tx viewport entry: it was absent from the previous state.
    viewport_new: Vec<bool>,
}

/// PH2: the dynamic mesh body and multimesh buffer digests under [`DigestPolicy::Never`]. They
/// are state identity only (no-op detection, `mesh-version`, `multimesh-version`): compared with
/// each other, never with a host's hash, and never written out by a client. So a 256-bit identity
/// far cheaper than SHA-256 in wasm serves: two XXH64 lanes seeded apart, the length, and a tag
/// (a different value from the SHA-256 of the same bytes, so the two never mix).
fn fast_identity(bytes: &[u8]) -> Hash {
    let mut out = [0u8; 32];
    out[..8].copy_from_slice(&crate::coding::xxh64(bytes, 0).to_le_bytes());
    out[8..16].copy_from_slice(&crate::coding::xxh64(bytes, 0x9e37_79b9_7f4a_7c15).to_le_bytes());
    out[16..24].copy_from_slice(&(bytes.len() as u64).to_le_bytes());
    out[24..].copy_from_slice(b"ph2-xxh\0");
    Hash(out)
}

impl Validator {
    /// `createRecordingValidator`'s session step: decodes the session record and checks
    /// `missing-session`, `root-canvas` and (/6) `viewport-entry`'s host-size rule.
    pub fn new(session_record: &[u8], offset: usize, opts: Options) -> Result<Validator, Error> {
        Self::new_session(session_record, offset, opts, None)
    }

    /// Build a native validator after explicitly offering rigid3d version 1 in hello.
    /// A matching grant is required and item metadata was not offered.
    #[cfg(feature = "rigid3d")]
    pub fn new_rigid3d(
        session_record: &[u8],
        offset: usize,
        mut opts: Options,
    ) -> Result<Validator, Error> {
        opts.item_meta = ItemMetaAsk::NotAsked;
        opts.canvas2d = Some(0);
        Self::new_session(session_record, offset, opts, Some(crate::rigid3d::VERSION))
    }

    /// [`Validator::new_rigid3d`] for a receiver that offered version 3. None of these
    /// constructors accepts another version's grant.
    #[cfg(feature = "rigid3d")]
    pub fn new_rigid3d_browser(
        session_record: &[u8],
        offset: usize,
        opts: Options,
    ) -> Result<Validator, Error> {
        Self::new_rigid3d_named(
            session_record,
            offset,
            opts,
            crate::rigid3d::BROWSER_VERSION,
        )
    }

    /// [`Validator::new_rigid3d`] for a receiver that offered version 4.
    #[cfg(feature = "rigid3d")]
    pub fn new_rigid3d_scene(
        session_record: &[u8],
        offset: usize,
        opts: Options,
    ) -> Result<Validator, Error> {
        Self::new_rigid3d_named(session_record, offset, opts, crate::rigid3d::SCENE_VERSION)
    }

    #[cfg(feature = "rigid3d")]
    fn new_rigid3d_named(
        session_record: &[u8],
        offset: usize,
        mut opts: Options,
        version: u32,
    ) -> Result<Validator, Error> {
        opts.item_meta = ItemMetaAsk::NotAsked;
        opts.canvas2d = Some(0);
        Self::new_session(session_record, offset, opts, Some(version))
    }

    fn new_session(
        session_record: &[u8],
        offset: usize,
        opts: Options,
        rigid3d_offered: Option<u32>,
    ) -> Result<Validator, Error> {
        let mut bufs = DecodeBufs::default();
        let mut tx = TxMeta::default();
        let decoded =
            meta::decode_record(session_record, offset, opts.version, &mut bufs, &mut tx)?;
        let session = match decoded {
            Decoded::Session(s) => *s,
            other => {
                let ty = match other {
                    Decoded::Transaction => "transaction",
                    Decoded::Resource(_) => "resource",
                    Decoded::End(_) => "end",
                    Decoded::ItemMeta(_) => "item_meta",
                    Decoded::ResourceHint(_) => "resource_hint",
                    Decoded::ResourceUnhint(_) => "resource_unhint",
                    Decoded::Session(_) => "session",
                    Decoded::Tween(_) => "tween",
                    Decoded::Flipbook(_) => "flipbook",
                    Decoded::LoadingPreview(_) => "loading_preview",
                    Decoded::InputEchoReady(_) => "input_echo_ready",
                    Decoded::InputEcho(_) => "input_echo",
                };
                return Err(Error::new(
                    "missing-session",
                    format!("the first record has type \"{ty}\""),
                ));
            }
        };
        if session.canvas2d.as_ref().is_some_and(|grant| {
            opts.canvas2d.is_some_and(|v| v != grant.version)
        }) {
            return Err(Error::new(
                "canvas2d-grant",
                "this consumer does not take the canvas2d grant",
            ));
        }
        let granted = session.rigid3d.then_some(session.rigid3d_version);
        if granted != rigid3d_offered {
            let detail = match (rigid3d_offered, granted) {
                (Some(_), None) => "required rigid3d grant is missing",
                (None, _) => "unsolicited rigid3d grant",
                _ => "rigid3d grant has another version than the offer",
            };
            return Err(Error::new("rigid3d-grant", detail));
        }
        tx.expect_rigid3d(session.rigid3d_version);
        let fixed_window = session.rigid3d && session.rigid3d_version != crate::rigid3d::SCENE_VERSION;
        if fixed_window && session.clear_color != [0.0, 0.0, 0.0, 1.0] {
            return Err(Error::new(
                "rigid3d-grant",
                "rigid3d requires opaque black session clear_color",
            ));
        }
        if fixed_window {
            // Exact comparisons, so a NaN is refused.
            let identity = [1.0, 0.0, 0.0, 1.0, 0.0, 0.0];
            for (requirement, met) in [
                ("content_scale_factor 1", session.content_scale_factor == 1.0),
                (
                    "host_visible_rect [0, 0, 640, 360]",
                    session.host_visible_rect == [0.0, 0.0, 640.0, 360.0],
                ),
                ("root_canvas_xform identity", session.root_canvas_xform == identity),
                ("host_final_xform identity", session.host_final_xform == identity),
            ] {
                if !met {
                    return Err(Error::new(
                        "rigid3d-grant",
                        format!("rigid3d requires session {requirement}"),
                    ));
                }
            }
        }
        if session.viewport.root_canvas != 1 {
            return Err(Error::new(
                "root-canvas",
                format!(
                    "session.viewport.root_canvas is {}, not 1",
                    session.viewport.root_canvas
                ),
            ));
        }
        {
            let v = &session.viewport;
            let visible = [
                session.host_visible_rect[2] as f64,
                session.host_visible_rect[3] as f64,
            ];
            let presentation = v.presentation_size.unwrap_or(v.logical_size);
            // the visible size the stretch gives
            // the presentation; the logical size unless expand/keep_width/keep_height widen it.
            let expected_visible = crate::meta::stretch_visible_size(
                &v.stretch,
                v.logical_size,
                presentation,
            );
            let visible_matches = visible == expected_visible;
            let expected = if v.host_window_size == presentation && visible_matches {
                "match"
            } else if !visible_matches {
                "degenerate-visible"
            } else {
                "degenerate-window"
            };
            if v.host_size_status != expected {
                return Err(Error::new(
                    "viewport-entry",
                    format!(
                        "session.viewport.host_size_status is \"{}\", expected \"{expected}\" from host_window_size/presentation_size/host_visible_rect",
                        v.host_size_status
                    ),
                ));
            }
        }
        let snap_declared = session.viewport.snap_2d.is_some_and(|(t, v)| t || v);
        let mm_op_declared = session.features.ops.iter().any(|o| o == "add_multimesh");
        let pt_op_declared = session.features.ops.iter().any(|o| o == "add_particles");
        let session_viewports_on = session.viewports == Some(ViewportsMode::On);
        let digest = match opts.digest {
            DigestPolicy::Inline => Some(wire::record_sha256(session_record)),
            DigestPolicy::Deferred | DigestPolicy::Never => None,
        };
        let version = opts.version;
        let flipbooks = session.client_flipbooks
            .then(|| Box::new(crate::flipbooks::Validation::new()));
        Ok(Validator {
            opts,
            no_prune: false,
            general_parser: false,
            skip_body_digests: false,
            skipping: false,
            skipped_tx: 0,
            session,
            rigid3d_world: None,
            rigid3d_named: None,
            rigid3d_scene: None,
            preview: None,
            preview_name_removals: 0,
            snap_declared,
            wire_shaders: None,
            state: ResolvedState::empty(version),
            delta: TxDelta::default(),
            idx: Index::default(),
            bytes_total: (MAGIC_LEN + session_record.len()) as u64,
            max_record_bytes: session_record.len() as u64,
            tx_count: 0,
            items_epoch: 0,
            full_count: 0,
            patch_count: 0,
            resource_records: 0,
            resource_bytes: 0,
            prev_seq: 0,
            prev_frame: None,
            max_id: [0; 6],
            carried: HashMap::new(),
            last_inline: None,
            last_texture: FastMap::default(),
            last_mesh: FastMap::default(),
            last_shader: FastMap::default(),
            last_material: FastMap::default(),
            last_multimesh: FastMap::default(),
            last_particles: FastMap::default(),
            end_seen: false,
            digests: vec![digest],
            bufs,
            tx,
            undo: Vec::new(),
            item_pool: Vec::new(),
            material_pool: Vec::new(),
            old_defaults: (Filter::Nearest, Repeat::Disabled),
            shader_time: None,
            dirty: Dirty::default(),
            removed: Removed::default(),
            was_new: Default::default(),
            names: HashMap::new(),
            since_tx: Vec::new(),
            names_delta: HashMap::new(),
            pruned: Vec::new(),
            released: Vec::new(),
            bodies: Vec::new(),
            mm_buffers: Vec::new(),
            mm_op_declared,
            pt_emits: Vec::new(),
            pt_op_declared,
            cv_stable: None,
            motion: None,
            motion_geometry: Vec::new(),
            motion_frames: Default::default(),
            history: Default::default(),
            pred_scratch: Default::default(),
            plain_ok: false,
            item_meta: ItemMetaTable::default(),
            item_meta_pending: None,
            tween_pending: None,
            tween_ready: None,
            input_echo_pending: None,
            input_echo_tx: None,
            input_echo_ready: None,
            tween_error: None,
            tween_registry: Default::default(),
            tween_time: None,
            flipbooks,
            hints: HashMap::new(),
            hints_fresh: Vec::new(),
            viewports_on: session_viewports_on,
            max_viewport_id: 0,
            viewport_new: Vec::new(),
        })
    }

    /// /15: the hint in effect for `hash` (render-stream.md "Resource hint and unhint records"), if any.
    pub fn loading_preview(&self) -> Option<&meta::LoadingPreview> {
        self.preview.as_ref()
    }

    /// An ok image entry or active hint names the decoded hash. Variants do not count.
    pub fn preview_named(&self, hash: &Hash) -> bool {
        self.hints.contains_key(hash) || self.names.get(hash).is_some_and(|n| n.preview_images > 0)
    }

    /// Advances when a decoded image hash loses its last image and hint name.
    pub(crate) fn preview_name_removals(&self) -> u64 {
        self.preview_name_removals
    }

    pub fn hint(&self, hash: &Hash) -> Option<&ResourceHint> {
        self.hints.get(hash).map(|h| &**h)
    }

    /// Select a hint at the time of the fetch. A texture named after its hint may
    /// still be awaiting the variant this receiver would take.
    pub fn hint_select(
        &self,
        hash: &Hash,
        delivery: &crate::delivery::DeliveryPrefs,
    ) -> Option<(Hash, &'static str, i64)> {
        if self
            .state()
            .textures
            .values()
            .any(|t| t.hash == Some(*hash) && delivery.awaits(t))
        {
            return None;
        }
        self.hint(hash).and_then(|h| delivery.select_hint(h))
    }

    /// /15: every hint in effect, keyed by hash (unordered; a prefetcher sorts by
    /// [`ResourceHint::priority`], then by the order it accepted them).
    pub fn hints(&self) -> impl Iterator<Item = &ResourceHint> {
        self.hints.values().map(|h| &**h)
    }

    pub fn options(&self) -> &Options {
        &self.opts
    }

    /// TAG1: the identity table (grant, strings, rows) as of the newest accepted transaction.
    pub fn item_meta(&self) -> &ItemMetaTable {
        &self.item_meta
    }

    /// TAG1: the accepted `item_meta` record awaiting its transaction, if any.
    pub fn item_meta_pending(&self) -> Option<&ItemMetaRecord> {
        self.item_meta_pending.as_deref()
    }

    /// TAG1: forget the `item_meta` record awaiting its transaction, for a receiver that drops
    /// that transaction unaccepted (W13c/W13d's held patches after a `predict-check` resync). A
    /// `full` record comes again before the full transaction that ends the resync.
    pub fn discard_item_meta_pending(&mut self) {
        self.item_meta_pending = None;
        self.input_echo_pending = None;
        self.tween_pending = None;
        self.tween_error = None;
        self.tween_ready = None;
        self.tween_registry = Default::default();
        if let Some(flipbooks) = &mut self.flipbooks {
            flipbooks.reset();
        }
    }
    /// The `input_echo` record associated with the last accepted transaction (read right after
    /// `accept` returns `Accepted::Transaction`).
    pub fn input_echo(&self) -> Option<&crate::input_echo::Record> {
        self.input_echo_tx.as_deref()
    }
    /// The ready record just accepted (read right after `accept` returns
    /// `Accepted::InputEchoReady`).
    pub fn input_echo_ready(&self) -> Option<&crate::input_echo::Ready> {
        self.input_echo_ready.as_ref()
    }
    pub fn tween_record(&self) -> Option<&crate::tweens::Record> {
        self.tween_ready.as_deref()
    }
    /// Events associated with the last accepted transaction.
    pub fn flipbook_record(&self) -> Option<&crate::flipbooks::Record> {
        self.flipbooks.as_ref()?.ready.as_deref()
    }
    /// Surviving announcements in the newest accepted host state, including folded transactions.
    pub fn flipbook_begins(&self) -> impl Iterator<Item = &std::sync::Arc<crate::flipbooks::Begin>> {
        self.flipbooks.iter().flat_map(|books| books.begins())
    }
    pub fn tween_time(&self) -> Option<i64> {
        self.tween_time
    }
    pub fn session(&self) -> &Session {
        &self.session
    }
    /// The resolved state after the last accepted transaction.
    pub fn state(&self) -> &ResolvedState {
        &self.state
    }
    /// World of the last accepted picture. A new session starts without a picture.
    pub fn rigid3d_world(&self) -> Option<&crate::rigid3d::World> {
        self.rigid3d_world.as_deref()
    }

    /// rigid3d 3 and 4: the session's `max_payload_bytes`, the most any payload of a picture may
    /// have. `None` in every other session.
    pub fn rigid3d_payload_limit(&self) -> Option<i64> {
        // Never granted without the feature.
        (cfg!(feature = "rigid3d") && self.session.rigid3d_missing.is_some())
            .then_some(self.session.resources.max_payload_bytes)
    }

    /// rigid3d 3 and 4: a body of `len` bytes for `hash`, fetched or already held, is at most
    /// [`Validator::rigid3d_payload_limit`]. A world payload is held to its entry's length,
    /// which is within it.
    pub fn check_rigid3d_body(&self, hash: &Hash, len: usize) -> Result<(), Error> {
        match self.rigid3d_payload_limit() {
            Some(max) if len as u64 > max.unsigned_abs() => Err(Error::new(
                "resource-invalid",
                format!(
                    "payload {}: {len} bytes, over the session's max_payload_bytes {max}",
                    hash.to_hex()
                ),
            )),
            _ => Ok(()),
        }
    }

    /// rigid3d 3 and 4: every payload `tx` declares, in its world and in its 2D tables, is at most
    /// [`Validator::rigid3d_payload_limit`], and a world that names a texture needs a session
    /// that permits RGBA8, the format of a world texture. What depends on the session and so is
    /// not the decoder's to check: `accept` runs it, and so does a receiver that decodes a
    /// transaction it holds back without accepting it. Every other session passes.
    pub fn check_rigid3d_payloads(&self, tx: &TxMeta, offset: usize) -> Result<(), Error> {
        let Some(max) = self.rigid3d_payload_limit() else {
            return Ok(());
        };
        let refused = |what: &str| {
            Err(Error::new(
                "rigid3d-world",
                format!("record at offset {offset}: a {what} payload exceeds max_payload_bytes"),
            ))
        };
        let materials = tx.rigid3d_named.as_deref();
        let scene = tx.rigid3d_scene.as_deref();
        let mut named = (materials.into_iter().flat_map(|w| w.payload_lengths()))
            .chain(scene.into_iter().flat_map(|w| w.payload_lengths()));
        if named.any(|len| i64::from(len) > max) {
            return refused("named");
        }
        if materials.is_some_and(|w| !w.textures.is_empty())
            || scene.is_some_and(|w| !w.textures.is_empty())
        {
            let permitted = &self.session.resources.permitted_formats;
            if !permitted.iter().any(|f| f == "RGBA8") {
                return Err(Error::new(
                    "rigid3d-world",
                    format!(
                        "record at offset {offset}: the world names a texture and \
                         permitted_formats has no RGBA8"
                    ),
                ));
            }
        }
        let textures = tx.textures.iter().flat_map(|t| {
            let variants = t.variants.iter().flat_map(|v| {
                let opacity = v.opacity.map(|(_, n)| i64::try_from(n).unwrap_or(i64::MAX));
                std::iter::once(v.payload_bytes).chain(opacity)
            });
            std::iter::once(t.payload_bytes).chain(variants)
        });
        let surfaces = tx
            .meshes
            .iter()
            .flat_map(|m| m.surfaces.iter().map(|s| s.payload_bytes));
        let shaders = tx.shaders.iter().map(|s| s.payload_bytes);
        if textures.chain(surfaces).chain(shaders).any(|n| n > max) {
            return refused("declared");
        }
        Ok(())
    }

    /// The accepted world of version 3, whose meshes and textures are names, not bytes.
    pub fn rigid3d_materials_world(&self) -> Option<&crate::rigid3d::materials::World> {
        self.rigid3d_named.as_deref()
    }

    /// The accepted world of version 4.
    pub fn rigid3d_scene_world(&self) -> Option<&crate::rigid3d::scene::World> {
        self.rigid3d_scene.as_deref()
    }

    /// What the last accepted transaction changed.
    /// I1: a counter that moves whenever an accepted transaction changed an item or a canvas
    /// (an entry added, removed or replaced by a different one). A transaction that re-sends
    /// identical entries, or changes only resources, leaves it: a static scene keeps one epoch
    /// across new seqs. With [`crate::apply::Applier::items_epoch`] it bounds when an item query
    /// may answer differently.
    pub fn items_epoch(&self) -> u64 {
        self.items_epoch
    }

    pub fn delta(&self) -> &TxDelta {
        &self.delta
    }
    /// Measure each accepted transaction's motion (`crate::motion`) with `params`, or stop (`None`).
    /// Off by default; on, it costs O(changed) per transaction at commit.
    pub fn set_motion(&mut self, params: Option<crate::motion::MotionParams>) {
        self.motion = params.map(|p| (p, crate::motion::TxMotion::default()));
        self.motion_geometry.clear();
        self.motion_frames.clear();
    }
    /// The motion params `set_motion` gave, or `None` while off.
    pub fn motion_params(&self) -> Option<&crate::motion::MotionParams> {
        self.motion.as_ref().map(|(p, _)| p)
    }
    /// The last accepted transaction's motion facts (its items, canvases and resources; a dynamic
    /// mesh body's displacement is the receiver's to add, `crate::motion::dynamic_mesh`), or `None`
    /// while off. Read right after `accept` returns `Accepted::Transaction`.
    pub fn motion(&self) -> Option<&crate::motion::TxMotion> {
        self.motion.as_ref().map(|(_, m)| m)
    }
    /// With motion on, the static meshes of the last accepted transaction that changed their
    /// payloads and kept their layout, with the surface hashes they replaced (in surface order)
    /// and whether the new payloads are a frame the mesh showed before (`motion::MeshFrames`):
    /// the receiver measures their geometry (`crate::motion::ingested`).
    pub fn motion_geometry(&self) -> &[(Id, Vec<Hash>, bool)] {
        &self.motion_geometry
    }
    /// The items of the newest accepted state whose commands `add_mesh` the mesh `mesh`.
    pub fn mesh_users(&self, mesh: Id) -> impl Iterator<Item = Id> + '_ {
        users(&self.idx.mesh_users, mesh)
    }
    /// The items of the newest accepted state whose commands `add_multimesh` the multimesh `mm`.
    pub fn multimesh_users(&self, mm: Id) -> impl Iterator<Item = Id> + '_ {
        users(&self.idx.mm_users, mm)
    }
    /// The verified payload of the last accepted resource record, when it carried `hash` (P3-SP:
    /// only the last one is kept; read it right after `accept` returns `Accepted::Resource`).
    pub fn inline_payload(&self, hash: &Hash) -> Option<&[u8]> {
        match &self.last_inline {
            Some((h, v)) if h == hash => Some(v.as_slice()),
            _ => None,
        }
    }
    /// D31: one digest per accepted record, session first (`None` under `Deferred` until set).
    pub fn record_digests(&self) -> &[Option<Hash>] {
        &self.digests
    }
    pub fn set_record_digest(&mut self, index: usize, h: Hash) {
        self.digests[index] = Some(h);
    }
    pub fn transactions(&self) -> i64 {
        self.tx_count
    }
    pub fn end_seen(&self) -> bool {
        self.end_seen
    }

    /// /11: the hashes the last accepted transaction pruned out of C (C ← C ∩ names(S)),
    /// ascending. Empty below /11, and after a resource or end record.
    pub fn pruned(&self) -> &[Hash] {
        &self.pruned
    }
    /// /11: the hashes that left names(S) at the last accepted transaction, ascending. Since
    /// C ⊆ names(S) after every transaction, these are exactly the hashes that left
    /// C ∪ names(S_n); a receiver's retention set H also holds names(S_d), which it keeps itself.
    /// [`Validator::pruned`] is a subset.
    pub fn released(&self) -> &[Hash] {
        &self.released
    }
    /// /11: whether `hash` is in the carried set C right now (records accepted since the last
    /// transaction included).
    pub fn is_carried(&self, hash: &Hash) -> bool {
        self.carried.contains_key(hash)
    }
    /// /11: the carried set C (unordered).
    pub fn carried(&self) -> impl Iterator<Item = &Hash> + '_ {
        self.carried.keys()
    }
    /// /11: |C|.
    pub fn carried_len(&self) -> usize {
        self.carried.len()
    }
    /// /11: whether the newest accepted state names `hash` (names(S), variants included).
    pub fn names_contains(&self, hash: &Hash) -> bool {
        self.names.contains_key(hash)
    }
    /// /11: |names(S)| of the newest accepted state.
    pub fn names_len(&self) -> usize {
        self.names.len()
    }
    /// /11: the last accepted transaction's dynamic mesh bodies (byte ranges of the record given
    /// to `accept`), for each mesh entry with a non-null `u8`, in entry then surface order.
    pub fn dynamic_bodies(&self) -> &[BodyRef] {
        &self.bodies
    }
    /// /11 (PM1): the last accepted transaction's multimesh buffers (byte ranges of the record
    /// given to `accept`), for each multimesh entry with a non-null `buffer_f`, in entry order.
    /// An `ok` entry of [`ResolvedState::multimeshes`] absent from this list kept its floats
    /// ("the floats you hold"). Empty after a resource or end record.
    pub fn multimesh_buffers(&self) -> &[MmBufferRef] {
        &self.mm_buffers
    }
    /// /12 (PM5): the last accepted transaction's
    /// `particle_emits`, in list order, with their floats. A receiver applies each emitter's
    /// configuration, then a restart if `restarts` moved, then these. Empty after a resource or
    /// end record, and below /12.
    pub fn particle_emits(&self) -> &[ParticleEmit] {
        &self.pt_emits
    }

    /// /13: the last accepted transaction as its /12
    /// record: the meta without `predict_check`, the predicted blocks reconstructed. Every
    /// byte range this validator reports for that transaction ([`Validator::dynamic_bodies`],
    /// [`Validator::multimesh_buffers`]) indexes this record, not the /13 one `accept` was given,
    /// so a /13 receiver feeds it to its /12 path unchanged. `None` below /13, after a resource
    /// or end record, and after a transaction refused past its meta (like `dynamic_bodies`, it
    /// is meaningless after any failed accept).
    pub fn plain_record(&self) -> Option<&[u8]> {
        if self.plain_ok {
            self.history.plain()
        } else {
            None
        }
    }

    /// The bytes the last accepted record's block ranges index: [`Validator::plain_record`] after
    /// a /13 transaction, else `record` itself (the record given to `accept`). What a receiver
    /// passes to `DynamicMeshes::ingest` and friends at every version.
    pub fn record_view<'a>(&'a self, record: &'a [u8]) -> &'a [u8] {
        self.plain_record().unwrap_or(record)
    }

    /// /13: the prediction history (H1, H2) after the last accepted transaction.
    pub fn prediction_history(&self) -> &crate::predict::History {
        &self.history
    }

    /// `inline-fetch-zero`: may a /11 receiver GET `hash` over
    /// HTTP now? Refused when `hash` is a non-variant name of the newest accepted state, or is in
    /// C, with `payload_bytes <= inline_max_bytes` (such a hash always arrives inline). Below /11
    /// every fetch is allowed.
    pub fn check_fetch(&self, hash: &Hash) -> Result<(), Error> {
        let inline_max = self.session.resources.inline_max_bytes;
        let named = self.names.get(hash).is_some_and(|n| n.required > 0);
        let carried = self
            .carried
            .get(hash)
            .is_some_and(|c| c.len() <= inline_max);
        if named || carried {
            return Err(Error::new(
                "inline-fetch-zero",
                format!(
                    "hash {} is {} with payload_bytes <= inline_max_bytes {inline_max}: a /11 receiver never fetches it",
                    hash.to_hex(),
                    if named {
                        "named by the newest accepted state"
                    } else {
                        "carried"
                    }
                ),
            ));
        }
        Ok(())
    }

    /// Decodes every later record with the general parser, for tests that compare it with the
    /// transaction fast path.
    #[doc(hidden)]
    pub fn set_general_parser(&mut self, on: bool) {
        self.general_parser = on;
    }

    /// W11c receiver sabotage `no-prune` (the W11c row): this receiver keeps
    /// C lifelong at /11, as a /10 receiver does, so a hash that returns is refused
    /// `resource-duplicate` when the host re-carries it. names(S) and [`Validator::released`] are
    /// kept as usual; [`Validator::pruned`] stays empty.
    pub fn set_no_prune(&mut self, on: bool) {
        self.no_prune = on;
    }

    /// W13d: the /13 decoder sabotage `no-predict-reset` ([`Options::no_predict_reset`]) set after
    /// the session, as a receiver names its sabotage once the session record opened its core.
    /// Takes effect from the next transaction.
    pub fn set_no_predict_reset(&mut self, on: bool) {
        self.opts.no_predict_reset = on;
    }

    /// PH2 sabotage `ph2-skip-body-digest`: dynamic mesh bodies resolve without a digest.
    pub fn set_skip_body_digests(&mut self, on: bool) {
        self.skip_body_digests = on;
    }

    /// W11d: the transport skipped one or more
    /// transactions (W11t's `coding` resync: a based message whose base is missing or that does
    /// not decode, and every based one after it until the full transaction the resync forces).
    /// The records that preceded them were accepted, but the states they named never were, so
    /// until the next transaction, which must be full: its seq may jump; `resource-duplicate`
    /// does not refuse a hash already in C (the host computed its records against a skipped
    /// base, which may have pruned it); `resource-unnamed` does not apply to those records; and
    /// after it C is pruned to names(S) whole, not by the delta (a skipped record may name
    /// nothing). C is then inline(S), the host's set (L1 holds again from there). Below /11 it
    /// only allows the seq jump.
    pub fn transport_skip(&mut self) {
        self.skipping = true;
        // TAG1: a pending item_meta record described a transaction the transport skipped.
        self.item_meta_pending = None;
        self.input_echo_pending = None;
        self.tween_pending = None;
        self.tween_error = None;
        self.tween_ready = None;
        self.tween_registry = Default::default();
        if let Some(flipbooks) = &mut self.flipbooks {
            flipbooks.reset();
        }
    }

    /// W11d: whether a transport skip awaits its full transaction.
    pub fn skipping(&self) -> bool {
        self.skipping
    }

    /// `finish()`: the end-of-stream verdict.
    pub fn finish(&self) -> Result<(), Error> {
        if self.tween_pending.is_some() {
            Err(Error::new("tween-association", "orphan tween at end of input"))
        } else if self.flipbooks.as_ref().is_some_and(|f| f.pending.is_some()) {
            Err(Error::new("flipbook-association", "orphan flipbook at end of input"))
        } else if self.input_echo_pending.is_some() {
            Err(Error::new("input-echo-association", "orphan input_echo at end of input"))
        } else if self.end_seen {
            Ok(())
        } else {
            Err(Error::new(
                "recording-incomplete",
                "the recording ends without an end record",
            ))
        }
    }
}

/// `validateRecording()`: the first error of a whole recording, or Ok.
pub fn validate_recording(data: &[u8], opts: Options) -> Result<(), Error> {
    let records = wire::split_records(data, opts.version)?;
    let Some(first) = records.first() else {
        return Err(Error::new(
            "missing-session",
            "the recording has no records",
        ));
    };
    let mut v = Validator::new(first.bytes(data), first.offset, opts)?;
    for r in &records[1..] {
        v.accept(r.bytes(data), r.offset)?;
    }
    v.finish()
}

#[cfg(test)]
mod tests;

#[cfg(test)]
#[path = "accept_diagnostics_tests.rs"]
mod accept_diagnostics_tests;

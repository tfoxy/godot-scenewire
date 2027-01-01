//! D7's applier: the resolved state to `gsw-canvas-draw-list`'s packed list, in O(changed) where
//! the change allows it (D29, Q14b).
//!
//! The walk is `RendererCanvasCull::_cull_canvas_item` (renderer_canvas_cull.cpp:293-482) without
//! y-sort, canvas groups, repeat and visibility notifiers (none reach the wire as supported):
//! canvases by `(layer, sublayer)`, children by `draw_index`, `draw_behind_parent` children before
//! their parent, per-z lists concatenated in z order, `modulate` composed down the tree with
//! `self_modulate` last, `visible`, the cull mask, the 0.007 alpha cut, and the clip as Godot's
//! integer scissor (`clip-derive.ts`'s rules: the rounded AABB of the transformed item rect
//! intersected with the clip owner's). An item is attached only when its global rect (custom rect, else
//! content rect) touches the viewport, borders included (`_attach_canvas_item_for_draw`; G7a: a custom
//! rect off screen hides on-screen content, gate 3's `cull` region).
//!
//! Three paths, chosen per transaction from what changed:
//! - nothing structural: item rows only (a transform or modulate change moves the subtree's rows),
//!   and an item whose re-lowered content keeps its shape overwrites its own vertex range;
//! - structural (order, visibility, z, clip, materials, textures, a content change of shape): the
//!   walk re-runs over the state and the index buffer and draw table are rebuilt; vertices stay in
//!   each item's slab range, so only changed items' vertices move.

pub mod ablation;
mod apply_tx;
mod assemble;
mod bindings;
mod cover;
mod cull;
pub mod dynamic;
mod flipbook;
pub mod geom;
pub mod lower;
mod skin;
mod lights;
mod lit_programs;
mod maps;
mod mips;
mod loading_previews;
pub mod material_residency;
pub mod meshes;
mod moves;
pub mod multimesh;
pub mod occlusion;
mod opaque_shader_fallback;
pub mod overrides;
pub mod movement;
pub mod particles;
pub mod payloads;
pub mod pick_snapshot;
pub mod programs;
pub mod globals;
pub mod residency;
mod restore;
pub mod retention;
mod rows;
pub mod static_cache;
#[cfg(test)]
mod static_cache_tests;
mod static_render;
pub mod surfaces;
mod late_inputs;
mod table_view;
pub use table_view::absolute_z;
mod texture_sync;
pub mod time;
mod walk;

#[cfg(test)]
mod shader_time_tests;

pub use gsw_canvas_draw_list::policy::{DamagePreset, ExecCaps, RenderPolicy, ShaderTime};

use crate::prof;
use crate::state::{
    BlendMode, Canvas, CanvasGroup, CanvasGroupMode, EntryStatus, Filter, Hash, Id, Item,
    LightMode, Param, Parent, ParentKind, Repeat, ResolvedState, ShaderSource, ShaderUse,
    TextureKind, TxDelta,
};
use geom::{Rect, Xform};
use gsw_canvas_draw_list::{
    Binding, Blend, Draw, DrawList, Format, Instance, InstancedDraw, Item as Row, Sampler,
    SamplerUniform, ScreenOp, ScreenOpKind, Target, Uniform, UniformValue, Vertex, BUILTIN_PROGRAM,
    DRAW_GROUP_CLIP, DRAW_GROUP_COMPOSITE, DRAW_INSTANCED, DRAW_MSDF, DRAW_SCISSOR,
    DRAW_SCREEN_OPS, DRAW_TO_BACK_BUFFER, DRAW_UNTEXTURED, ITEM_UNTEXTURED, SCREEN_TEXTURE,
    WHITE_TEXTURE,
};
use lower::{LDraw, Lowered, TexRef};
use payloads::{MeshGeometry, PayloadStore, TexturePixels};
use programs::{ProgramEntry, ProgramInfo};
use std::collections::{BTreeMap, HashMap, HashSet};
use std::hash::BuildHasherDefault;
use table_view::*;

/// G7o2: the applier's id-keyed maps hash with the validator's [`IdHasher`] (SipHash was a few
/// per cent of a walk); nothing depends on their iteration order. G7o3: the mesh residency and
/// the texture names too.
pub(crate) type IdMap<V> = HashMap<Id, V, BuildHasherDefault<crate::validate::IdHasher>>;
type IdSet = HashSet<Id, BuildHasherDefault<crate::validate::IdHasher>>;
type IntegerBuild = BuildHasherDefault<gsw_canvas_draw_list::integer_hash::IntegerHasher>;
type IntegerIdSet = HashSet<Id, IntegerBuild>;

/// The root viewport as the applier draws it.
#[derive(Clone, Copy, Debug)]
pub struct Viewport {
    pub width: u32,
    pub height: u32,
    /// Straight RGBA (the session's `clear_color` block).
    pub clear: [f32; 4],
    /// Applied before every canvas transform (the stretch, identity when the presentation size
    /// equals the logical size).
    pub global_xform: Xform,
    /// `viewport.canvas_cull_mask`.
    pub cull_mask: u32,
    pub format: Format,
}

/// Receiver sabotages that live in the applier: each one exists
/// only to fail a check, and each is defined on the applied state so the native receiver's
/// predicted (shot, region) sets apply unchanged.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct ApplySabotage {
    /// Native `ignore-clip`: every item draws unclipped.
    pub ignore_clip: bool,
    /// Native `clip-before-clear`: an item's clip is set only when the wire
    /// value changes, and a content change of the item resets it to unclipped.
    pub clip_before_clear: bool,
    /// Native `reupload`: every named image is uploaded again at every transaction.
    pub reupload: bool,
    /// Native `stale-texture` (G6a): a resident RGBA8 image keeps its first payload.
    pub stale_texture: bool,
    /// Native `ignore-material`: no item gets its material (mix blend, shaded).
    pub ignore_material: bool,
    /// Native `ignore-canvas-modulate`: the root canvas's modulate is never applied.
    pub ignore_canvas_modulate: bool,
    /// Native `ignore-canvas-stacking`: canvases keep creation (id) order, layers ignored.
    pub ignore_canvas_stacking: bool,
    /// GSW-only `ignore-z`: each canvas draws in `draw_index` walk order, never per z.
    pub ignore_z: bool,
    /// Native `stale-param` (G55e): a material's parameters are the ones it had when it became
    /// resident (named by an item); later changes never reach its uniforms.
    pub stale_param: bool,
    /// GSW-only `blend-swap` (G7s): every effective `add` blend draws `sub` and every `sub` draws
    /// `add`.
    pub blend_swap: bool,
    /// Native `screen-copy-per-reader` (P3-ST): a back-buffer copy before every screen-reading
    /// item, where GLES3 takes one per canvas before the first.
    pub screen_copy_per_reader: bool,
    /// Native and GSW `shader-time-frozen` (P3-TM): the host's shader time is ignored, so every
    /// `TIME` reads 0 (a receiver that never follows the carried time).
    pub shader_time_frozen: bool,
    /// Native `drop-canvas-group` (CG1, CG3): every /10 `canvas_group` is ignored (no
    /// clip_children, no CanvasGroup), as if `canvas_item_set_canvas_group_mode` never ran.
    pub drop_canvas_group: bool,
    /// Native `full-backbuffer-copy` (CG1, CG3): every /10 `copy_to_backbuffer` copies the whole
    /// target (`Rect2()`), its rect dropped.
    pub full_backbuffer_copy: bool,
    /// GSW-only `no-flipbook` (PM3): a `particles_animation` CanvasItemMaterial draws as its
    /// builtin blend, its template's vertex() (the flipbook over INSTANCE_CUSTOM.z) never run:
    /// what GSW drew before PM3.
    pub no_flipbook: bool,
    /// Native and GSW `ignore-identity-transform` (UIT): every /11 `use_identity_transform` is
    /// ignored, so a global-coordinate `CPUParticles2D` draws through its ancestors' transform a
    /// second time: what every receiver drew before UIT.
    pub ignore_identity_transform: bool,
    /// GSW-only `arena-upload` (GLJ): every texture upload is copied into the draw list's byte
    /// arena instead of shared with the payload store, as before GLJ, so a frame that uploads the
    /// whole texture set (a viewer's first apply) holds a second copy of it at once.
    pub arena_upload: bool,
    /// `canvas-texture-deps-dropped`: omit diffuse and proxy target dependencies, so textures
    /// lowered before their images arrive keep drawing white or remain skipped.
    pub canvas_texture_deps_dropped: bool,
    /// The sabotages that act on the lowering (G7t: `drop-msdf`, `ignore-set-transform`,
    /// `ignore-clip-ignore`, `ignore-nine-patch-axis`, `polygon-winding`).
    pub lower: lower::LowerSabotage,
    /// The sabotages that act on mesh residency (G7t: native `drop-mesh-surface`, `stale-mesh`).
    pub mesh: meshes::MeshSabotage,
}

/// A shader the applier draws without its code this transaction, first time per (shader, hash):
/// `applied.json` `unsupported[]` `{seq, item: null, name: "shader_set_code", reason, shader}`.
#[derive(Clone, PartialEq, Debug)]
pub struct ShaderRefusal {
    pub shader: Id,
    pub hash: Hash,
    pub reason: &'static str,
    pub detail: Box<str>,
}

/// What one binding slot draws: the effective material, the canvas whose modulate it takes after
/// the program, the item when the program has instance uniforms, and the code's hash.
/// A program that reads a canvas texture's maps also has one slot per canvas texture and sampler
/// it draws (`maps.rs`).
#[derive(Clone, Copy, PartialEq, Eq, Hash, Debug, PartialOrd, Ord)]
pub struct BindingKey {
    pub material: Id,
    pub canvas: Id,
    pub item: Option<Id>,
    pub hash: Hash,
    /// The canvas texture and its sampler bits, for a draw of one by a program that reads its
    /// maps; `None` for the item's own slot.
    pub map: Option<(Id, u32)>,
}

/// Applier-level typed shortcuts beyond the lowering's (G7x "Scope").
#[derive(Clone, Copy, PartialEq, Eq, Debug, Hash, PartialOrd, Ord)]
pub enum ApplyShortcut {
    /// A custom `ShaderMaterial` draws with the builtin program (`slice-shader-builtin`, G7s).
    ShaderBuiltin,
    /// An unsupported material, or one naming an unsupported shader: drawn with the default
    /// material.
    MaterialUnsupportedDefault,
    /// Sibling (or canvas) ties: drawn in wire append order (Godot's sort is unstable; the wire
    /// declares `draw-index-tie` / `canvas-stacking-tie`).
    TieAppendOrder,
    /// A draw whose texture had no resident pixels at assembly: not drawn.
    TextureNotResident,
    /// A material whose shader code is deferred (loading, or unavailable) with no program: what
    /// it draws is not drawn.
    ShaderUnavailable,
    /// A material whose program is still linking ([`Applier::mark_linking`]): what it draws is
    /// not drawn until the link settles.
    ShaderLinking,
    /// A material whose shader reads a global the table does not supply ([`globals`]): drawn as
    /// other unsupported materials are.
    ShaderGlobal,
    /// render-stream/16 (viewport-surfaces-design.md Q5a): a clear `never` / `next_frame`
    /// surface drawn once per received frame, not per host frame: approximate.
    ViewportAccumulation,
    /// A surface samples itself (transparent) or one later in Godot's order (its previous
    /// contents, as in Godot).
    ViewportFeedback,
    /// A surface larger than the context's largest texture side: refused, samples transparent.
    ViewportTooLarge,
    /// A due surface Godot's order cannot place (an inactive parent, or an endless parent
    /// chain): not drawn.
    ViewportOrder,
    /// `canvas2d`: a texture reduced on upload is sampled with a mipmap filter: it gets no lower
    /// levels and draws with the plain filter.
    TextureLevelsReduced,
    /// `canvas2d`: the grant states a nonzero `mipmap_bias`, which is not applied.
    MipmapBiasIgnored,
}

impl ApplyShortcut {
    pub fn as_str(self) -> &'static str {
        match self {
            ApplyShortcut::ShaderBuiltin => "slice-shader-builtin",
            ApplyShortcut::MaterialUnsupportedDefault => "slice-material-unsupported-default",
            ApplyShortcut::TieAppendOrder => "slice-tie-append-order",
            ApplyShortcut::TextureNotResident => "texture-not-resident-skipped",
            ApplyShortcut::ShaderUnavailable => "shader-unavailable-skipped",
            ApplyShortcut::ShaderLinking => "shader-linking-skipped",
            ApplyShortcut::ShaderGlobal => "shader-global-unavailable",
            ApplyShortcut::ViewportAccumulation => "viewport-accumulation",
            ApplyShortcut::ViewportFeedback => "viewport-feedback",
            ApplyShortcut::ViewportTooLarge => "viewport-too-large",
            ApplyShortcut::ViewportOrder => "viewport-order",
            ApplyShortcut::TextureLevelsReduced => "texture-levels-reduced",
            ApplyShortcut::MipmapBiasIgnored => "mipmap-bias-ignored",
        }
    }
}

/// Why a transaction took the structural path (bits of [`ApplyStats::why`]).
pub struct Why;
impl Why {
    pub const FIRST: u32 = 1;
    pub const DEFAULTS: u32 = 1 << 1;
    pub const MATERIAL: u32 = 1 << 2;
    pub const TEXTURE_SIZE: u32 = 1 << 3;
    pub const ITEM_REMOVED: u32 = 1 << 4;
    pub const ITEM_ADDED: u32 = 1 << 5;
    pub const CONTENT_SHAPE: u32 = 1 << 6;
    pub const ORDER_KEY: u32 = 1 << 7;
    pub const DEPENDENCY: u32 = 1 << 8;
    pub const CANVAS: u32 = 1 << 9;
    pub const COMPACT: u32 = 1 << 10;
    pub const MOVE_FALLBACK: u32 = 1 << 11;
    /// PH2: a move took a parked item on or off screen (re-assembled, not re-walked).
    pub const MOVE_ATTACH: u32 = 1 << 12;
    /// TAG2: the client's override table hid or showed a subtree (or moved one the rows-only
    /// path cannot follow), so the walk ran.
    pub const OVERRIDE: u32 = 1 << 13;
    /// I4: a move or a re-lowering reached a canvas group's owner, an item above one or an item
    /// in one's subtree (whose rects make the group's range, rect and synthesized rect), or
    /// `back_buffer_always_walks` holds and the state has a group or a copy.
    pub const BACK_BUFFER: u32 = 1 << 14;
    pub const NAMES: [&'static str; 15] = [
        "first",
        "defaults",
        "material",
        "texture-size",
        "item-removed",
        "item-added",
        "content-shape",
        "order-key",
        "dependency",
        "canvas",
        "compact",
        "move-fallback",
        "move-attach",
        "override",
        "back-buffer",
    ];
}

/// Per-apply counters (one frame).
#[derive(Clone, Debug, Default)]
pub struct ApplyStats {
    pub structural: bool,
    /// Why the walk ran ([`Why`] bits; 0 when it did not).
    pub why: u32,
    /// The transaction re-assembled the index buffer and draw table without re-walking.
    pub reassembled: bool,
    /// Native diagnostics only (`rs-core-check apply-bench`): the walk's and the assembly's time.
    pub walk_us: f64,
    pub assemble_us: f64,
    pub relowered: u32,
    pub relowered_in_place: u32,
    pub rows_written: u32,
    pub attached_items: u32,
    /// Lowered draws of the attached items (what the frame should paint).
    pub lowered_draws: u32,
    /// Lowered draws not emitted because their texture was not resident (typed).
    pub assembly_skips: u32,
    /// Draws in the packed list.
    pub emitted_draws: u32,
    /// Draw calls an executor that merges adjacent equal-state draws issues.
    pub expected_calls: u32,
    /// I4: items holding /10 `canvas_group` or `copy_to_backbuffer` state after this apply.
    pub back_buffer_items: u32,
    pub texture_uploads: u32,
    pub texture_upload_bytes: u64,
    pub texture_frees: u32,
    /// Items plus non-root canvases this transaction created and freed (applied.json's
    /// `transactions[].created` / `freed`).
    pub created: u32,
    pub freed: u32,
    /// Non-root canvases created (`resources.canvases_created`).
    pub canvases_created: u32,
    /// G7g: the native receiver's canvas calls (the former GDScript applier's `_apply_canvas`, in `rs_applier.gd`, removed in G7gd): attach and
    /// remove (`resources.canvas_attach`) and stacking sets (`resources.canvas_stacking_sets`,
    /// none under the `ignore-canvas-stacking` sabotage).
    pub canvas_attach: u32,
    pub canvas_stacking_sets: u32,
    /// Commands of the items whose content was (re)lowered (`commands_replayed`), and of those the
    /// MSDF and mesh ones (`msdf_commands`, `mesh_commands`).
    pub commands_replayed: u32,
    pub msdf_commands: u32,
    pub mesh_commands: u32,
    pub vertex_count: u32,
    pub index_count: u32,
    /// Item-space program bindings live after this transaction, and how many changed.
    pub bindings: u32,
    pub bindings_changed: u32,
    /// The cover walk ([`Applier::cover_walk`]): covers found, and the draws and back-buffer
    /// operations of the assembled table left out of the list because nothing they paint is seen.
    pub covers: u32,
    pub covered_draws: u32,
    pub covered_ops: u32,
    /// Of `covered_draws`, the draws left out because they change no pixel at all (a zero source
    /// alpha under a blend that keeps the destination).
    pub noop_draws: u32,
    /// The cover walk's tile half ([`Applier::set_cover_tiles`]): owners of depth tiles, draws
    /// listed for a depth test against them, and the pixels of those draws' bounds the tiles hide.
    pub tile_covers: u32,
    pub tile_tested: u32,
    pub tile_hidden_px: u32,
    /// Owners the tile half classified afresh (the rest kept what an earlier apply found).
    pub tile_classified: u32,
    /// Tile memo diagnostics over the tile walks since the current apply began.
    pub tile_runs: u32,
    pub tile_considered: u32,
    pub tile_replaced: u32,
    pub tile_fresh: u32,
    pub tile_kept: u32,
    pub tile_hold_failures: [u32; gsw_canvas_draw_list::cover::tiles::HOLD_FAILURE_REASONS.len()],
    pub tile_attribute_failures:
        [u32; gsw_canvas_draw_list::cover::tiles::HOLD_ATTRIBUTE_REASONS.len()],
}

#[derive(Clone, PartialEq, Debug)]
struct StructKey {
    parent: Option<crate::state::Parent>,
    children: Vec<Id>,
    visible: bool,
    draw_index: i64,
    z_index: i64,
    z_relative: bool,
    behind: bool,
    clip: bool,
    custom_rect: bool,
    custom_rect_rect: [f32; 4],
    visibility_layer: u32,
    texture_filter: Filter,
    texture_repeat: Repeat,
    material: Option<Id>,
    use_parent_material: bool,
    /// CG3: the /10 item state (a state-only patch changes the group ranges and copy points).
    canvas_group: Option<CanvasGroup>,
    copy_to_backbuffer: Option<[f32; 4]>,
    /// UIT: the /11 item flag (what the item draws with, not its children).
    use_identity_transform: bool,
    skeleton: Option<Id>,
    light_mask: u32,
}

impl StructKey {
    /// Whether `it` still has this key (no clone of its children).
    fn matches(&self, it: &Item) -> bool {
        self.parent == it.parent
            && self.children == it.children
            && self.visible == it.visible
            && self.draw_index == it.draw_index
            && self.z_index == it.z_index
            && self.z_relative == it.z_relative
            && self.behind == it.behind
            && self.clip == it.clip
            && self.custom_rect == it.custom_rect
            && self.custom_rect_rect == it.custom_rect_rect
            && self.visibility_layer == it.visibility_layer
            && self.texture_filter == it.texture_filter
            && self.texture_repeat == it.texture_repeat
            && self.material == it.material
            && self.use_parent_material == it.use_parent_material
            && self.canvas_group == it.canvas_group
            && self.copy_to_backbuffer == it.copy_to_backbuffer
            && self.use_identity_transform == it.use_identity_transform
            && self.skeleton == it.skeleton
            && self.light_mask == it.light_mask
    }

    fn of(it: &Item) -> Self {
        StructKey {
            parent: it.parent,
            children: it.children.clone(),
            visible: it.visible,
            draw_index: it.draw_index,
            z_index: it.z_index,
            z_relative: it.z_relative,
            behind: it.behind,
            clip: it.clip,
            custom_rect: it.custom_rect,
            custom_rect_rect: it.custom_rect_rect,
            visibility_layer: it.visibility_layer,
            texture_filter: it.texture_filter,
            texture_repeat: it.texture_repeat,
            material: it.material,
            use_parent_material: it.use_parent_material,
            canvas_group: it.canvas_group,
            copy_to_backbuffer: it.copy_to_backbuffer,
            use_identity_transform: it.use_identity_transform,
            skeleton: it.skeleton,
            light_mask: it.light_mask,
        }
    }
}

type MaterialKey = (EntryStatus, Option<Id>);
/// A custom shader's hash decides its program (blend, light mode, binding), so code changes walk.
type ShaderKey = (EntryStatus, Option<crate::state::Builtin>, Option<Hash>);

/// The effective material of an item as the walk sees it.
#[derive(Clone, Copy, Debug)]
struct MaterialEff {
    blend: Blend,
    unshaded: bool,
    light_only: bool,
    /// A custom shader drawn as an item-space program: (material, code hash).
    program: Option<(Id, Hash)>,
    /// P3-ST: that program reads the screen (`Some(mipmaps)`, mipmaps being GLES3's
    /// `uses_screen_texture_mipmaps`): the applier marks GLES3's copy points.
    screen: Option<bool>,
    /// the effective material reads the screen but
    /// is not drawn with its code (refused on the wire or here): the item's own draws are dropped,
    /// since a screen reader drawn plain covers what it would have read.
    skip: bool,
}

const NO_MATERIAL: MaterialEff = MaterialEff {
    blend: Blend::Mix,
    unshaded: false,
    light_only: false,
    program: None,
    screen: None,
    skip: false,
};

/// [`NO_MATERIAL`], or a dropped item when the refused material reads the screen.
const fn refused(reads_screen: bool) -> MaterialEff {
    MaterialEff {
        skip: reads_screen,
        ..NO_MATERIAL
    }
}

/// A lowering's texture dependencies and the draw state it used for each.
type TexDraws = Vec<(Id, lower::TexDraw)>;

/// PH2: the dependency pass's reverse index. An item is listed under every texture and mesh its
/// lowering read when the lowering was installed (and in `instanced` when it read a multimesh or
/// particles), and is never unlisted: a listing can be stale (the item was removed, or no longer
/// reads it) or repeated, so the pass checks each listed item with the full scan's own test. What
/// it must never miss is an item whose current lowering reads a changed dependency, and every
/// installed lowering's dependencies are listed. Rebuilt from the items when the stale listings
/// outgrow the live ones.
#[derive(Default)]
struct DepIndex {
    tex: IdMap<Vec<Id>>,
    mesh: IdMap<Vec<Id>>,
    instanced: Vec<Id>,
    skinned: Vec<Id>,
    /// Listings made since the last rebuild.
    entries: usize,
}

impl DepIndex {
    /// List `id` under each dependency of `new` that `old` (its previous lowering) did not read.
    fn note(&mut self, id: Id, old: Option<&ItemRec>, new: (&Lowered, &TexDraws, &[(Id, i64)])) {
        let (lowered, tex_draws, mesh_versions) = new;
        for (t, _) in tex_draws {
            if !old.is_some_and(|o| o.tex_draws.iter().any(|(u, _)| u == t)) {
                self.tex.entry(*t).or_default().push(id);
                self.entries += 1;
            }
        }
        for (m, _) in mesh_versions {
            if !old.is_some_and(|o| o.mesh_versions.iter().any(|(n, _)| n == m)) {
                self.mesh.entry(*m).or_default().push(id);
                self.entries += 1;
            }
        }
        if lowered.skin.is_some() && !old.is_some_and(|o| o.lowered.skin.is_some()) {
            self.skinned.push(id);
            self.entries += 1;
        }
        let instanced = |l: &Lowered| !l.multimesh_deps.is_empty() || !l.particles_deps.is_empty();
        if instanced(lowered) && !old.is_some_and(|o| instanced(&o.lowered)) {
            self.instanced.push(id);
            self.entries += 1;
        }
    }

    /// Start over from the live items when the listings are mostly stale.
    fn maybe_rebuild(&mut self, items: &IdMap<ItemRec>) {
        if self.entries < 4096 || self.entries < 4 * items.len() {
            return;
        }
        self.tex.clear();
        self.mesh.clear();
        self.instanced.clear();
        self.entries = 0;
        let mut ids: Vec<Id> = items.keys().copied().collect();
        ids.sort_unstable();
        for id in ids {
            let rec = &items[&id];
            self.note(id, None, (&rec.lowered, &rec.tex_draws, &rec.mesh_versions));
        }
    }
}

struct ItemRec {
    row: u32,
    /// Extra normal bases share this item's transform, colour and light selection.
    extra_rows: Vec<([f32; 4], u32)>,
    /// Held selection bounds, including a group's grown rectangle, while baked.
    baked_region: Option<(Rect, i32, Id)>,
    content_version: i64,
    // A plain freeze kept the old points after the host changed their pose.
    skin_stale: bool,
    /// Whether the held item had commands (canvas groups distinguish empty command lists).
    has_commands: bool,
    lowered: Lowered,
    vstart: u32,
    vcap: u32,
    key: StructKey,
    xform: [f32; 6],
    modulate: [f32; 4],
    self_modulate: [f32; 4],
    /// Texture draw states and mesh versions the lowering used.
    tex_draws: TexDraws,
    mesh_versions: Vec<(Id, i64)>,
    // The last walk's results.
    /// The walk (`Applier::walk_serial`) that last visited the item: it is visited when that is
    /// the last walk (G7o3: a walk does not reset every record).
    walked: u64,
    /// The transform handed to children (`parent's · xform`).
    final_xform: Xform,
    /// UIT: the transform the item draws with (its row, its clip and cull rects): `final_xform`,
    /// or its canvas's transform alone under `use_identity_transform`
    /// (renderer_canvas_cull.cpp:257, :373-377).
    draw_xform: Xform,
    /// The modulate handed to children (`modulate * parent's`).
    child_modulate: [f32; 4],
    /// The canvas modulate this item's row multiplies in (white for unshaded materials).
    canvas_modulate: [f32; 4],
    /// The canvas the item was walked under, and whether its material is unshaded.
    canvas: Id,
    unshaded: bool,
    light_only: bool,
    /// Drawn with an item-space program: the canvas modulate is the binding's, not the row's.
    program_bound: bool,
    /// P3-ST: the last walk's [`MaterialEff::screen`].
    screen: Option<bool>,
    /// `clip-before-clear` sabotage: the clip the native receiver last sent, and the one in effect.
    clip_shadow: bool,
    clip_eff: bool,
    /// The last walk's scissor for this item (its own or its clip owner's), rounded.
    scissor: Option<Rect>,
    /// The last walk found its global rect touching the viewport (attached when it draws).
    on_screen: bool,
    /// The [`Applier`] apply serial that last lowered this item's content.
    lowered_at: u64,
    /// PH2: (walk serial, index) of the item's attach entry in that walk's list, set by a walk
    /// that parks (`Applier::parking`).
    attach_at: (u64, u32),
}

// Within one canvas, sort by (raised, z index) before considering attach order.
type AttachZ = (bool, i32);

#[derive(Clone, Copy, Debug)]
struct Attach {
    item: Id,
    z: AttachZ,
    scissor: Option<[i32; 4]>,
    blend: Blend,
    /// `Draw::program`: 0, or a binding slot + 1.
    program: u32,
    /// G7o3: the item's texture filter and repeat with the state's defaults applied (a change of
    /// either re-walks: the item's order key, or the transaction's defaults).
    filter: Filter,
    repeat: Repeat,
    /// G7o3: the position in the walk's attach order.
    order: u32,
    /// CG3: the entry's global rect as Godot's `global_rect_cache` holds it (a group owner's
    /// grown by its margins), which an enclosing group's rect merges.
    global_rect: Rect,
    /// CG3: the group owner whose range this entry begins (`canvas_group_owner`; the outermost of
    /// nested owners whose ranges begin here, as the last write wins in Godot).
    group_start: Option<Id>,
    /// CG3: the item's `canvas_group` (None under `drop-canvas-group`) and `copy_to_backbuffer`
    /// (the whole target, `[0; 4]`, under `full-backbuffer-copy`).
    canvas_group: Option<CanvasGroup>,
    copy: Option<[f32; 4]>,
    /// CG3: the item's effective material is set (Godot's `material.is_null()` test for a group
    /// owner's program).
    has_material: bool,
    /// Whether its lowered draws are emitted (a `copy_to_backbuffer` entry is attached for its
    /// copy even when it draws nothing).
    emit: bool,
    /// Draws a synthesized rectangle for an empty canvas group or an opaque shader fallback.
    synth: bool,
    /// PH2: whether it emits when on screen (`emit` is this and on screen).
    would_emit: bool,
    /// PH2: an off-screen item that would emit, attached only to hold its place in the walk's
    /// order, so a move that brings it on screen (or takes an on-screen one off) re-assembles
    /// instead of re-walking. `assemble` skips it as if it were not attached (Godot does not
    /// attach it: renderer_canvas_cull.cpp:247).
    parked: bool,
}

/// CG3: what a walk found of one group owner with a range (Godot's `canvas_group` state on an
/// owner whose `_attach_canvas_item_for_draw` set a `canvas_group_owner`).
#[derive(Clone, Copy, Debug)]
struct GroupInfo {
    group: CanvasGroup,
    /// The owner's `global_rect_cache`: the copy region of a clip group, the mip-chain region.
    global_rect: Rect,
    /// It draws a synthesized rect ([`Applier::group_quads`]).
    synth: bool,
}

/// CG3: one attach entry's draws in [`Applier::assemble`]'s order, with the back-buffer
/// operations (`ops` range of the assembly's scratch list) that run before them.
#[derive(Clone, Copy, Debug)]
struct Emit {
    /// The attach entry, or `u32::MAX` for operations alone (an entry that draws nothing).
    at: u32,
    ops: (u32, u32),
    /// [`DRAW_TO_BACK_BUFFER`], [`DRAW_GROUP_CLIP`] or [`DRAW_GROUP_COMPOSITE`].
    flags: u32,
    /// The group program flag alone (drawn builtin, mix).
    group: u32,
    /// A clip-and-draw owner's plain pass into its own group.
    pre: bool,
    opens_group: bool,
    closes_group: bool,
}

/// `Rect2::grow`.
fn grow(r: Rect, by: f32) -> Rect {
    [r[0] - by, r[1] - by, r[2] + by * 2.0, r[3] + by * 2.0]
}

/// CG3: the region a GLES3 back-buffer function works on for `r` (texture_storage.cpp:3201-3283):
/// `Rect2i(Rect2)` (each component truncated toward zero); `Rect2i()` is the whole `width` x
/// `height` target, anything else is intersected with it (`Rect2i::intersection`: `[0; 4]`, which
/// does nothing, when they do not overlap). `[x, y, w, h]`.
fn back_buffer_region(r: &Rect, width: u32, height: u32) -> [i32; 4] {
    let [x, y, w, h] = r.map(|v| v as i32);
    if [x, y, w, h] == [0; 4] {
        return [0, 0, width as i32, height as i32];
    }
    let (x0, y0) = (x.max(0), y.max(0));
    let (x1, y1) = ((x + w).min(width as i32), (y + h).min(height as i32));
    if x1 <= x0 || y1 <= y0 {
        return [0; 4];
    }
    [x0, y0, x1 - x0, y1 - y0]
}

/// G7o2: the largest gap (in elements) [`Applier`] merges between two dirty ranges: 16 item rows
/// (768 bytes), 64 vertices (2.3 KB), 256 indices (1 KB).
const DIRTY_GAP_ROWS: u32 = 16;
const DIRTY_GAP_VERTICES: u32 = 64;
const DIRTY_GAP_INDICES: u32 = 256;

/// Whether re-lowering `rec`'s content to `new` without a walk would leave the walk's results
/// stale. The walk reads an item's content only for whether it draws at all, its clip rect (a
/// clipping item without a custom rect), and the rect of Godot's attach test: a walked item
/// without a custom rect whose new rect moves it on or off screen.
fn content_needs_walk(
    viewport: &Viewport,
    walk_serial: u64,
    it: &Item,
    rec: &ItemRec,
    new: &Lowered,
) -> bool {
    let old = &rec.lowered;
    if new.draws.is_empty() != old.draws.is_empty() {
        return true;
    }
    if it.custom_rect || new.rect == old.rect {
        return false;
    }
    if it.clip {
        return true;
    }
    let vp = [0.0, 0.0, viewport.width as f32, viewport.height as f32];
    rec.walked == walk_serial
        && geom::intersects_inclusive(&vp, &geom::xform_rect(&rec.draw_xform, &new.rect))
            != rec.on_screen
}

/// I4: whether `it` sits in the subtree of a canvas group owner of `owners` (not counting itself).
fn under_group(owners: &HashSet<Id>, state: &ResolvedState, it: &Item) -> bool {
    let mut p = it.parent;
    while let Some(Parent {
        kind: ParentKind::Item,
        id,
    }) = p
    {
        if owners.contains(&id) {
            return true;
        }
        p = state.items.get(&id).and_then(|i| i.parent);
    }
    false
}

/// I4: whether re-lowering `it`'s content from `old` to `new` without a walk would leave a canvas
/// group's walk results stale. A group's range and rect are what its subtree attached and those
/// entries' global rects (renderer_canvas_cull.cpp:186-245): a re-lowered owner (its commands
/// decide whether it draws a synthesized rect, its rect merges into the group's) or an item in an
/// owner's subtree whose rect changed walks. Whether something draws at all is
/// [`content_needs_walk`]'s.
fn relowering_reaches_group(
    owners: &HashSet<Id>,
    state: &ResolvedState,
    it: &Item,
    old: &Lowered,
    new: &Lowered,
) -> bool {
    if owners.is_empty() {
        return false;
    }
    if owners.contains(&it.id) {
        return true;
    }
    if it.custom_rect || new.rect == old.rect {
        return false;
    }
    under_group(owners, state, it)
}

/// I4: whether a rows-only move of the subtrees under `roots` would leave a canvas group's walk
/// results stale: a root that is an owner, sits above one or sits in one's subtree (the owner's
/// range rects, and its synthesized rect in the owner's space, move apart). A
/// `copy_to_backbuffer` item copies its own untransformed rect (rasterizer_canvas_gles3.cpp:413-419)
/// and is attached wherever it is (renderer_canvas_cull.cpp:249), so its moves are any item's, and
/// what it samples is read from the target when it draws, not from the walk.
fn moves_reach_group(owners: &HashSet<Id>, state: &ResolvedState, roots: &[Id]) -> bool {
    if owners.is_empty() || roots.is_empty() {
        return false;
    }
    for r in roots {
        if owners.contains(r)
            || state
                .items
                .get(r)
                .is_some_and(|it| under_group(owners, state, it))
        {
            return true;
        }
    }
    owners.iter().any(|g| {
        let mut p = state.items.get(g).and_then(|i| i.parent);
        while let Some(Parent {
            kind: ParentKind::Item,
            id,
        }) = p
        {
            if roots.contains(&id) {
                return true;
            }
            p = state.items.get(&id).and_then(|i| i.parent);
        }
        false
    })
}

/// G7o3: the canvas a walk is under, and the modulate its shaded rows multiply in.
struct WalkCanvas {
    id: Id,
    layer: i64,
    sublayer: i64,
    modulate: [f32; 4],
    /// UIT: the canvas transform (`viewport.global_xform · canvas.xform`), what an item under
    /// `use_identity_transform` draws with (`_current_camera_transform`).
    xform: Xform,
}

/// The visible pose produced by one cull step, shared with ancestor-chain validation.
struct CullPose {
    final_xf: Xform,
    draw_xf: Xform,
    modulate: [f32; 4],
    raise: bool,
}

/// G7o3: a replaced lowering's buffers (see [`Applier::lower_item`]).
#[derive(Default)]
struct Spare {
    lowered: Lowered,
    tex_draws: TexDraws,
    mesh_versions: Vec<(Id, i64)>,
}

/// Client-local rendering while a named image payload has not arrived.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub enum LoadingPlaceholder {
    #[default]
    White,
    None,
    Preview,
}

/// The applier: owns the packed list it fills.
pub struct Applier {
    /// Configure before the first apply; white preserves the standard fallback.
    pub loading_placeholder: LoadingPlaceholder,
    loading_previews: HashMap<(Hash, Option<crate::meta::PreviewRegion>), std::sync::Arc<crate::meta::LoadingPreview>>,
    loading_preview_revision: u64,
    loading_previews_pruned_at: Option<u64>,
    preview_applied_revision: u64,
    preview_gpu: loading_previews::GpuPreviews,
    /// Bitmap text diagnostics, opt-in; never enabled by normal clients.
    census_text: bool,
    pub tweens: crate::tweens::Playback,
    flipbooks: Option<Box<flipbook::Flipbooks>>,
    pub list: DrawList,
    /// Client-owned TIME pin; absent keeps the carried clock. No TIME reader still uses 0.
    pub pinned_shader_time: Option<f32>,
    pub policy: RenderPolicy,
    /// G7o4: `list.merged_draw_count()` as of the last `assemble`.
    expected_calls: Option<u32>,
    viewport: Viewport,
    /// `canvas2d`: the cull mask and clear colour of the applied state's root view. They replace
    /// those of every viewport [`Applier::set_viewport`] is given.
    root_view: Option<(u32, [f32; 4])>,
    items: IdMap<ItemRec>,
    free_rows: Vec<u32>,
    /// Resident textures, native semantics (`residency`); the GPU holds the `ok` images.
    resident: IdMap<residency::Resident>,
    /// Uploads awaiting a successful draw (including context restoration).
    pub uploaded_hashes: HashSet<Hash, payloads::HashBuild>,
    /// `canvas2d`: the lower levels wanted and being fetched ([`mips`]).
    levels: mips::LevelState,
    /// `canvas2d`: the grant's mipmap sampling; `None` draws level 0 alone.
    mips: Option<mips::MipSampling>,
    lighting_enabled: bool,
    lit_registry: lit_programs::Registry,
    lit_usage: lit_programs::Usage,
    light_index: lights::Index,
    /// `canvas2d`: a program's samplers started or stopped sampling lower levels: its draws are
    /// assembled again.
    lower_changed: bool,
    names: residency::Names,
    /// The texture ids `prepare` chose for this transaction (G7q: for every transaction prepared
    /// since the last apply).
    pending: std::collections::BTreeSet<Id>,
    prepared: bool,
    /// G7q (credit window 2): a receiver may accept several transactions before one apply. The
    /// one prepared transaction's delta (`last_delta`), and from the second on their merge
    /// (`merged`, TxDelta::merge), which `apply` and `needed` use instead of the caller's delta
    /// (the newest transaction's alone). Both are None after an apply.
    last_delta: Option<TxDelta>,
    merged: Option<TxDelta>,
    /// This transaction's texture accounting.
    pub account: residency::TextureAccount,
    pub sabotage: ApplySabotage,
    /// which payload of an ok image texture is fetched and
    /// uploaded; the default is `decoded` alone (the base hash, as before /9).
    pub delivery: crate::delivery::DeliveryPrefs,
    /// G8kp: the stream's wire version; `uploads[]` name D3's encoding from /9 only.
    pub stream_version: u8,
    /// The resident hash to draw while keeping the current version's payload under `keep`
    /// or while an equal-version UASTC upgrade is deferred. It can also be the old content that
    /// stands in for deferred new content, which the entry then no longer names.
    kept: HashMap<Id, Hash, payloads::HashBuild>,
    /// Payloads a live client chose not to wait for ([`Applier::defer`]). A texture with no
    /// usable resident payload, or a mesh or shader that needs one, skips its draws until
    /// the payload reaches the store and [`Applier::absorb_deferred`] re-syncs it.
    deferred: HashSet<Hash, payloads::HashBuild>,
    /// Custom shader code hashes whose program the adapter is still linking
    /// ([`Applier::mark_linking`]): not pending, and what their materials draw is omitted, as for
    /// deferred code, until [`Applier::set_program`] registers the program or its refusal.
    linking: HashSet<Hash, payloads::HashBuild>,
    /// Textures [`Applier::restore_unavailable`] took out of residency (their payload left the
    /// store and the client could not fetch it again): the next apply re-lowers what draws them,
    /// as `sync_textures`' `resized`.
    restore_resized: Vec<Id>,
    /// [`Applier::take_refused_bodies`]: refused hashes, and their replacements to fetch.
    refused_bodies: (Vec<Hash>, Vec<Hash>),
    attach: Vec<Attach>,
    vertex_holes: u32,
    /// The canvas, material, shader and canvas-texture entries the last walk used: a full
    /// transaction re-lists every entry, so changes are found by comparison, not by presence.
    canvases: IdMap<Canvas>,
    /// Only what the walk reads (status and shader; status and builtin): a parameter or code
    /// change re-walks nothing (G7a: hd-patch animates a material parameter every frame).
    materials: IdMap<MaterialKey>,
    shaders: IdMap<ShaderKey>,
    canvas_textures: IdMap<crate::state::Texture>,
    pub shortcut_totals: BTreeMap<&'static str, u64>,
    pub stats: ApplyStats,
    first: bool,
    /// G7s: the adapter's program (or refusal) per custom shader code hash.
    programs: HashMap<Hash, ProgramEntry, payloads::HashBuild>,
    programs_dirty: bool,
    /// MRA: a program was registered or replaced since the last binding refresh.
    programs_changed: bool,
    /// The globals table of the last applied transaction ([`globals`]).
    globals: Vec<Param>,
    /// The names the current apply saw change in it.
    changed_globals: Vec<Box<str>>,
    /// The registered programs that declare globals, as registered; `programs` holds what each
    /// draws by under the table.
    global_programs: HashMap<Hash, ProgramInfo, payloads::HashBuild>,
    /// MRA: per binding slot, the key its values were last computed for, and the texture ids
    /// they read (sampler parameters, shader defaults, a canvas texture's diffuse): a slot is
    /// refreshed only when one of its inputs changed ([`Applier::refresh_bindings`]).
    binding_inputs: Vec<Option<(BindingKey, Vec<Id>)>>,
    binding_pending: Vec<bool>,
    #[cfg(test)]
    binding_refreshes: u32,
    /// MRA diagnostics (`rs-core-check material-diff`): refresh every live binding at every
    /// apply, the refresh before MRA, the oracle the incremental one is compared against.
    pub always_refresh_bindings: bool,
    /// MRA sabotage `mra-skip-binding`: a binding whose material the transaction upserted is not
    /// refreshed for that reason (the differential must catch it).
    pub skip_binding_refresh: bool,
    /// Live binding slots by key, each slot's key, and the free slots.
    binding_slots: HashMap<BindingKey, u32>,
    binding_keys: Vec<Option<BindingKey>>,
    free_slots: Vec<u32>,
    /// Keys the last walk attached (the rest are released after it).
    walk_keys: HashSet<BindingKey>,
    /// The slots held for canvas textures' maps (`maps.rs`); the walk does not release them.
    map_bindings: usize,
    /// This transaction's new shader refusals (the adapter drains them into `unsupported[]`).
    pub shader_refusals: Vec<ShaderRefusal>,
    refusals_reported: HashSet<(Id, Hash)>,
    /// `stale-param`: each resident material's parameters as they were when it became resident.
    stale_params: HashMap<Id, Vec<Param>>,
    /// Binding slots whose values changed in this transaction (`shader-param-parity` evidence).
    pub bindings_changed: Vec<u32>,
    tween_material_dirty: Vec<Id>,
    /// The native receiver's shader/material residency, for applied.json's /5 counters.
    material_residency: material_residency::MaterialResidency,
    pub material_counts: material_residency::MaterialCounts,
    /// Mesh residency (G7t), and this transaction's `mesh_uploads` rows in `meshes.uploads`.
    pub meshes: meshes::MeshResidency,
    /// G7o2: the apply count; an item's `lowered_at` names the apply that last lowered it.
    serial: u64,
    /// I1: moves when an item record is created or freed or an item is re-lowered
    /// ([`Applier::items_epoch`]).
    items_epoch: u64,
    // Only movement-enabled receivers retain relowered IDs until their next capture.
    movement_bounds_dirty: Option<IdSet>,
    /// G7o2: the previous assembly's buffers, reused (and compared) by the next.
    spare_indices: Vec<u32>,
    spare_draws: Vec<Draw>,
    /// G7o3: the buffers of the last lowering an item's re-lowering replaced, reused by the next.
    spare: Spare,
    /// G7o3: the walk count, from 1 (a record's `walked` names the walk that last visited it).
    walk_serial: u64,
    /// G7o2 diagnostics (`rs-core-check walk-diff`): walk and re-assemble at every apply, the
    /// oracle the incremental paths are compared against.
    pub always_walk: bool,
    /// PH2: who reads which texture, mesh, multimesh or particles in its lowering, so the
    /// dependency pass visits the dependents of what changed instead of every item.
    deps: DepIndex,
    /// PH2 diagnostics (`rs-core-check client-diff`): the dependency pass scans every item, as
    /// before PH2 (the oracle of the [`DepIndex`] pass).
    pub always_scan_dependencies: bool,
    /// PH2 sabotage `ph2-skip-dep-texture` (`client-diff`): the index pass ignores the
    /// dependents of textures that changed, so a texture resize leaves stale lowerings.
    pub skip_dep_textures: bool,
    /// PH2: the last walk parked off-screen items ([`Attach::parked`]): it ran with no canvas
    /// group or back-buffer copy in the state (their ranges and rects read the attached entries
    /// alone) and not under `move_walks`.
    parking: bool,
    /// PH2: a move flipped a parked entry this apply (re-assemble).
    move_attach: bool,
    /// PH2 diagnostics (`rs-core-check client-diff`): no parking, so a move on or off screen
    /// re-walks (`Why::MOVE_FALLBACK`), as before PH2 (the oracle).
    pub move_walks: bool,
    /// PH2 sabotage `ph2-park-stale` (`client-diff`): a move on or off screen updates the item's
    /// record but not its parked entry, so it keeps drawing (or not) where it was.
    pub park_stale: bool,
    /// CG3: items holding /10 `canvas_group` or `copy_to_backbuffer` state. While any does, the
    /// walk parks nothing (a parked entry would sit in a group's range).
    back_buffer_items: HashSet<Id>,
    /// I4: the items of `back_buffer_items` holding `canvas_group` state. A group's range, rect
    /// and synthesized rect are its descendants' global rects, which the rows-only and in-place
    /// paths do not revisit: a move or re-lowering that reaches one walks
    /// ([`moves_reach_group`], [`relowering_reaches_group`]).
    group_owners: HashSet<Id>,
    /// I4 diagnostics (the oracle of the scoped rule): every apply walks while the state holds any
    /// group or copy, as before I4 (`Why::BACK_BUFFER`).
    pub back_buffer_always_walks: bool,
    /// CG3: the last walk's group owners with a range.
    groups: IdMap<GroupInfo>,
    /// The four vertices of each synthesized rectangle: their first index in
    /// `list.vertices`.
    group_quads: IdMap<u32>,
    /// CG3: [`Applier::assemble`]'s scratch lists, reused.
    spare_emits: Vec<Emit>,
    spare_ops: Vec<ScreenOp>,
    /// PM3: GLES3 stores a multimesh's colours and custom data as half floats
    /// (mesh_storage.cpp:1808, `Math::make_half_float`): the instances round them so when the
    /// session's `engine.rendering_method` is `gl_compatibility` (the adapter sets it).
    pub half_instances: bool,
    /// PM3: each instanced draw's instance range, from the last `assemble`, in draw order.
    mm_slots: Vec<MmSlot>,
    /// PM3: each drawn multimesh's mesh as last seen (a `set_mesh` re-names the mesh residency).
    mm_mesh: IdMap<Option<Id>>,
    /// PM3: instances written since the session began (evidence).
    pub instances_written: u64,
    /// PM3: `add_multimesh` commands lowered into instanced draws since the session began.
    pub multimesh_commands: u64,
    /// PM6b: `add_particles` commands lowered into instanced draws since the session began.
    pub particles_commands: u64,
    /// PM6b: each drawn emitter's draw pass mesh as last seen.
    pt_mesh: IdMap<Option<Id>>,
    /// PM6b: [`particles::ParticleBuffers::membership`] at the last apply.
    pt_membership: u64,
    /// the client's override table, the ids changed
    /// since it was last composed, and whether a change needs the walk (visibility, clip, raise).
    overrides: IdMap<overrides::Override>,
    movement_order: IdMap<i64>,
    /// Opt-in cached-subtree registration and shared lifecycle diagnostics.
    pub static_cache: static_cache::StaticCache,
    static_render: static_render::StaticRender,
    ov_changed: Vec<Id>,
    ov_walk: bool,
    pub ov_sabotage: overrides::OverrideSabotage,
    /// TAG2 `onItemsRemoved`: the removed ids, logged only while an extension listens.
    removed_log: Option<Vec<Id>>,
    /// Reused by the read-only ancestry query, with the same hasher as the item map.
    ancestry_seen: std::sync::Mutex<HashSet<Id, BuildHasherDefault<crate::validate::IdHasher>>>,
    /// HIT1: the client's mouse filters ([`overrides::HIT_INPUT`] / [`overrides::HIT_IGNORE`]
    /// per item, as its extensions know them). Read by `pick` only.
    hit_filters: IdMap<u8>,
    /// ID2: the order `pick` reads (HIT1's draw order unless the client chose Godot's tree order).
    pick_order: overrides::PickOrder,
    /// TAG2: inside `apply` (the sabotage `override-fast-path-miss` acts there only).
    in_apply: bool,
    /// Frozen subtree: the frozen membership -- every item under a frozen root, mapped to
    /// that root, kept across applies so a held subtree survives its own removal until its root
    /// is unfrozen (the root names which held records an unfreeze releases: a held record whose
    /// state entry is gone has no parent chain left). `apply` tests `frozen.is_empty()` once.
    frozen: IdMap<Id>,
    /// Local display held above tween sampling until this member is unfrozen.
    frozen_display: IdMap<crate::tweens::Display>,
    /// FRZ-HOOK: the texture and mesh ids the held records draw from (`frozen_resources`), cached
    /// until the membership or a held record changes (`frozen_res_dirty`).
    frozen_res: (IntegerIdSet, IntegerIdSet),
    frozen_res_dirty: bool,
    /// FRZ-HOOK: the table's `frozen` flags changed since the membership was last synced.
    frozen_dirty: bool,
    /// FRZ-HOOK: frozen roots cleared (or removed) since the last apply; a full item reconcile
    /// at the next apply re-reads their subtrees from the state.
    unfrozen: Vec<Id>,
    /// FRZ-HOOK: a root was unfrozen; the next apply re-reads every item and drops stale records.
    reconcile_frozen: bool,
    /// The cover walk (`gsw_canvas_draw_list::cover`, applier side in `cover.rs`): after every
    /// apply, draws and back-buffer operations whose every pixel a later opaque draw overwrites
    /// before anything reads it are left out of the list, as are draws that change no pixel at
    /// all (a zero source alpha under a blend that keeps the destination;
    /// [`Applier::set_cover_noops`]) and the copies only they read. It changes no pixel. On by
    /// default; off for A/B measurements and as the oracle the culled list is compared against.
    pub cover_walk: bool,
    /// The executor's largest texture side (`MAX_TEXTURE_SIZE`): it reduces a larger texture at
    /// upload (`gsw_canvas_draw_list::downscale_factor`), and the cover walk then counts a texel
    /// opaque only where the whole block it was reduced from is. An adapter sets the real value;
    /// the default, 2048, is the smallest a WebGL2 or GLES3 context may report. 0: no limit.
    pub max_texture_side: u32,
    map_opacity_active: bool,
    cover: cover::CoverState,
    /// render-stream/16 viewport surfaces (surfaces.rs). The `viewports` core option: false
    /// applies the viewport table but builds no surface pass (every `viewport` texture samples
    /// transparent).
    pub viewports_enabled: bool,
    /// The root's surface passes; None while the state holds no viewport.
    pub surfaces: Option<Box<surfaces::SurfaceSet>>,
    /// Set on a surface applier: the viewport it draws and the rows it walks.
    surface: Option<Box<surfaces::SurfaceView>>,
    /// Resident `viewport` textures: texture id to viewport id (what a draw of it samples).
    surface_aliases: IdMap<Id>,
    /// Bumped by every program registration, so surface appliers copy the root's programs only
    /// when they changed.
    programs_epoch: u64,
    /// A surface applier's rows changed: the next apply walks.
    force_walk: bool,
    withheld_fills: occlusion::WithheldFills,
    opaque_shader_items: IntegerIdSet,
    opaque_shader_items_changed: bool,
    opaque_shader_rects: IdMap<Rect>,
    /// A change to receiver options or lost residency invalidated all surface appliers.
    surfaces_rebuild: bool,
}

/// PM3: one instanced draw's range in `list.instances` and what fills it.
#[derive(Clone, Copy, Debug)]
struct MmSlot {
    multimesh: Id,
    /// PM6b: `multimesh` is a particles id and the buffer the shell's simulation.
    particles: bool,
    draw_xform: Option<Xform>,
    first: u32,
    count: u32,
    /// The buffer serial ([`multimesh::MmBuffer::serial`]) last written; 0: not yet.
    written: u64,
}

/// The texture and mesh tables as the lowering sees them.
struct TableView<'a> {
    lighting_enabled: bool,
    state: &'a ResolvedState,
    payloads: &'a PayloadStore,
    meshes: &'a meshes::MeshResidency,
    /// G8kp: D3's choice decides which payload the store must hold for a texture to draw.
    delivery: &'a crate::delivery::DeliveryPrefs,
    /// Images drawing a resident payload instead of the newly selected variant.
    kept: &'a HashMap<Id, Hash, payloads::HashBuild>,
    loading_placeholder: LoadingPlaceholder,
    previews: &'a loading_previews::GpuPreviews,
}

/// A canvas's modulate (white under the `ignore-canvas-modulate` sabotage for the root canvas,
/// which is the only canvas the native receiver's `canvas_set_modulate` skip touches).
/// MRA: [`programs::param`] for many names over one parameter list: the first non-`nil`
/// parameter of each name, from a table built once when the list is long.
struct ParamIndex<'p> {
    params: &'p [Param],
    map: Option<HashMap<&'p str, &'p Param>>,
}

impl Applier {
    pub fn new(viewport: Viewport) -> Self {
        let target = Target {
            width: viewport.width,
            height: viewport.height,
            format: viewport.format,
            clear: viewport.clear,
            // The root viewport is Godot's non-transparent render target (D7; G7s: blends keep
            // its alpha, mul and disabled draw straight colour, rasterizer_canvas_gles3.cpp:742-798).
            opaque: true,
            surface: gsw_canvas_draw_list::ROOT_SURFACE,
        };
        Applier {
            loading_placeholder: LoadingPlaceholder::default(),
            loading_previews: HashMap::new(),
            loading_preview_revision: 0,
            loading_previews_pruned_at: None,
            preview_applied_revision: 0,
            preview_gpu: Default::default(),
            census_text: false,
            tweens: Default::default(),
            flipbooks: None,
            list: DrawList::new(target),
            pinned_shader_time: None,
            policy: RenderPolicy::default(),
            expected_calls: None,
            viewport,
            root_view: None,
            items: IdMap::default(),
            free_rows: Vec::new(),
            resident: IdMap::default(),
            uploaded_hashes: HashSet::default(),
            levels: mips::LevelState::default(),
            mips: None,
            lighting_enabled: false,
            lit_registry: Default::default(),
            lit_usage: Default::default(),
            light_index: lights::Index::default(),
            lower_changed: false,
            names: residency::Names::default(),
            pending: Default::default(),
            prepared: false,
            last_delta: None,
            merged: None,
            account: Default::default(),
            sabotage: ApplySabotage::default(),
            delivery: crate::delivery::DeliveryPrefs::default(),
            kept: HashMap::default(),
            deferred: HashSet::default(),
            linking: HashSet::default(),
            restore_resized: Vec::new(),
            refused_bodies: Default::default(),
            stream_version: crate::wire::LATEST,
            attach: Vec::new(),
            vertex_holes: 0,
            canvases: IdMap::default(),
            materials: IdMap::default(),
            shaders: IdMap::default(),
            canvas_textures: IdMap::default(),
            shortcut_totals: BTreeMap::new(),
            stats: ApplyStats::default(),
            first: true,
            programs: HashMap::default(),
            programs_dirty: false,
            programs_changed: false,
            globals: Vec::new(),
            changed_globals: Vec::new(),
            global_programs: HashMap::default(),
            binding_inputs: Vec::new(),
            binding_pending: Vec::new(),
            #[cfg(test)]
            binding_refreshes: 0,
            always_refresh_bindings: false,
            skip_binding_refresh: false,
            binding_slots: HashMap::new(),
            binding_keys: Vec::new(),
            free_slots: Vec::new(),
            walk_keys: HashSet::new(),
            map_bindings: 0,
            shader_refusals: Vec::new(),
            refusals_reported: HashSet::new(),
            stale_params: HashMap::new(),
            bindings_changed: Vec::new(),
            tween_material_dirty: Vec::new(),
            material_residency: Default::default(),
            material_counts: Default::default(),
            meshes: meshes::MeshResidency::default(),
            serial: 0,
            items_epoch: 0,
            movement_bounds_dirty: None,
            spare_indices: Vec::new(),
            spare_draws: Vec::new(),
            spare: Spare::default(),
            walk_serial: 1,
            always_walk: false,
            deps: DepIndex::default(),
            always_scan_dependencies: false,
            skip_dep_textures: false,
            parking: false,
            move_attach: false,
            move_walks: false,
            park_stale: false,
            back_buffer_items: HashSet::new(),
            group_owners: HashSet::new(),
            back_buffer_always_walks: false,
            groups: IdMap::default(),
            group_quads: IdMap::default(),
            spare_emits: Vec::new(),
            spare_ops: Vec::new(),
            half_instances: false,
            mm_slots: Vec::new(),
            mm_mesh: IdMap::default(),
            instances_written: 0,
            multimesh_commands: 0,
            particles_commands: 0,
            pt_mesh: IdMap::default(),
            pt_membership: 0,
            overrides: IdMap::default(),
            movement_order: IdMap::default(),
            static_cache: static_cache::StaticCache::default(),
            static_render: static_render::StaticRender::default(),
            ov_changed: Vec::new(),
            ov_walk: false,
            ov_sabotage: overrides::OverrideSabotage::default(),
            removed_log: None,
            ancestry_seen: Default::default(),
            hit_filters: IdMap::default(),
            pick_order: overrides::PickOrder::Drawn,
            in_apply: false,
            frozen: IdMap::default(),
            frozen_display: IdMap::default(),
            frozen_res: Default::default(),
            frozen_res_dirty: false,
            frozen_dirty: false,
            unfrozen: Vec::new(),
            reconcile_frozen: false,
            cover_walk: true,
            max_texture_side: 2048,
            map_opacity_active: false,
            cover: cover::CoverState::default(),
            viewports_enabled: true,
            surfaces: None,
            surface: None,
            surface_aliases: IdMap::default(),
            programs_epoch: 0,
            force_walk: false,
            withheld_fills: Default::default(),
            opaque_shader_items: IntegerIdSet::default(),
            opaque_shader_items_changed: false,
            opaque_shader_rects: IdMap::default(),
            surfaces_rebuild: false,
        }
    }

    /// G7s: register what draws custom shader code `hash` (its item-space program, or a typed
    /// refusal). Takes effect at the next `apply` (with no transaction waiting, a
    /// [`Applier::revisit`]); ends a [`Applier::mark_linking`].
    pub fn set_program(&mut self, hash: Hash, entry: ProgramEntry) {
        let linked = self.linking.remove(&hash);
        let entry = self.entry_under_globals(hash, entry);
        if linked || self.programs.get(&hash) != Some(&entry) {
            self.programs.insert(hash, entry);
            self.programs_dirty = true;
            self.programs_epoch += 1;
        }
    }

    /// The adapter began linking the program for custom shader code `hash` and has not read its
    /// status (a driver links in the background): the shader is not pending any more, and a
    /// material drawn by it draws nothing of its own (as for deferred code, never shaderless or
    /// as its builtin) until [`Applier::set_program`] registers the program or its refusal. A
    /// hash that already has an entry is left as it is.
    pub fn mark_linking(&mut self, hash: Hash) {
        if !self.programs.contains_key(&hash) {
            self.linking.insert(hash);
        }
    }

    /// Cancel a held definition that no live material references. No program was begun;
    /// clearing its omission flag lets a later use of the hash request it again.
    pub fn cancel_linking(&mut self, hash: Hash) {
        self.linking.remove(&hash);
    }

    /// Whether `hash`'s program is still linking ([`Applier::mark_linking`]).
    pub fn is_linking(&self, hash: &Hash) -> bool {
        self.linking.contains(hash)
    }

    pub fn program_entry(&self, hash: &Hash) -> Option<&ProgramEntry> {
        self.programs.get(hash)
    }

    /// The custom shaders the named materials name that have no program entry yet: (shader id,
    /// code hash, source), ascending by id (`_named_shader_ids`). Call after [`Applier::prepare`];
    /// the adapter transpiles each (payload code from the store, `withheld` code from its
    /// library) and calls [`Applier::set_program`] before `apply`.
    pub fn pending_shaders(&self, state: &ResolvedState) -> Vec<(Id, Hash, ShaderSource)> {
        let mut out = Vec::new();
        for sid in self.names.named_shaders(state) {
            let Some(s) = state.shaders.get(&sid) else {
                continue;
            };
            // PM3: a CanvasItemMaterial's template runs as code only with `particles_animation`
            // (its vertex() reads INSTANCE_CUSTOM); every other one is its blend and light mode.
            if s.builtin.as_ref().is_some_and(|b| !b.particles_animation) {
                continue;
            }
            let (Some(hash), Some(source)) = (s.hash, s.source) else {
                continue;
            };
            if !self.programs.contains_key(&hash) && !self.linking.contains(&hash) {
                out.push((sid, hash, source));
            }
        }
        out
    }

    /// [`Applier::pending_shaders`] without the shaders whose code is deferred and not in `store`
    /// yet (a live client's unavailable code: its users are not drawn until it arrives, when it is
    /// pending again and compiles before the apply that draws them).
    pub fn pending_shaders_held(
        &self,
        state: &ResolvedState,
        store: &PayloadStore,
    ) -> Vec<(Id, Hash, ShaderSource)> {
        let mut out = self.pending_shaders(state);
        if !self.deferred.is_empty() {
            out.retain(|(_, h, _)| !self.deferred.contains(h) || store.shaders.contains_key(h));
        }
        out
    }

    /// The key binding slot `slot` draws (None: free).
    pub fn binding_key(&self, slot: u32) -> Option<BindingKey> {
        self.binding_keys.get(slot as usize).copied().flatten()
    }

    pub fn viewport(&self) -> &Viewport {
        &self.viewport
    }

    /// Replace root presentation geometry without discarding retained scene or resource state.
    /// The next apply (or reapply) walks again and the executor receives a full frame. Prepared
    /// transactions keep ownership of their provisions and apply; non-root surfaces keep their
    /// own viewport sizes and retained targets.
    pub fn set_viewport(&mut self, mut viewport: Viewport) {
        // A resize states the session's mask and clear colour; the stream's root view wins.
        if let Some((cull_mask, clear)) = self.root_view {
            viewport.cull_mask = cull_mask;
            viewport.clear = clear;
        }
        self.cover_unswap();
        if !self.static_cache.is_empty()
            && (self.viewport.width != viewport.width
                || self.viewport.height != viewport.height
                || self.viewport.global_xform != viewport.global_xform
                || self.viewport.format != viewport.format
                || self.viewport.clear != viewport.clear
                || self.viewport.cull_mask != viewport.cull_mask)
        {
            self.invalidate_all_static(static_cache::InvalidationReason::Target);
        }
        self.viewport = viewport;
        self.list.target.width = viewport.width;
        self.list.target.height = viewport.height;
        self.list.target.format = viewport.format;
        self.list.target.clear = viewport.clear;
        self.force_walk = true;
        // Vertex-stage canvas matrices are global-coordinate binding inputs too.
        self.binding_inputs.fill(None);
        // Cover/group/tile memos and executor damage all consume this full invalidation.
        self.list.dirty.all = true;
        self.list.dirty.draws = true;
    }

    /// `canvas2d`: take the root view of the state being applied. A surface has its own mask
    /// and inherits the root's clear colour (surfaces.rs), so only the root applier takes it.
    pub(super) fn sync_root_view(&mut self, state: &ResolvedState) {
        if self.surface.is_some() {
            return;
        }
        self.root_view = state
            .root_view
            .map(|v| (v.canvas_cull_mask, v.clear_color));
        if let Some((cull_mask, clear)) = self.root_view {
            if (cull_mask, clear) != (self.viewport.cull_mask, self.viewport.clear) {
                self.set_viewport(self.viewport);
            }
        }
    }

    /// The last walk's paint order (diagnostics and the `ordering-model` test): each attached
    /// item with its final transform and composed modulate, in draw order.
    pub fn paint_order(&self) -> Vec<(Id, Xform, [f32; 4])> {
        self.attach
            .iter()
            .filter_map(|a| {
                let rec = self.items.get(&a.item)?;
                let row = self.list.items.get(rec.row as usize)?;
                Some((a.item, row.xform, row.modulate))
            })
            .collect()
    }

    /// Every item's current lowering (G7t's `lowering-parity`: the vertex arrays compared with
    /// make_expected.py's hand lowering), by id.
    pub fn lowered_items(&self) -> Vec<(Id, &Lowered)> {
        let mut out: Vec<(Id, &Lowered)> =
            self.items.iter().map(|(id, r)| (*id, &r.lowered)).collect();
        out.sort_by_key(|(id, _)| *id);
        out
    }

    /// Each visited item's scissor (`clip-parity`): `Some(rect)` as `[x0, y0, x1, y1)` when it or
    /// an ancestor clips, `None` when nothing clips it; unvisited items are absent.
    pub fn scissors(&self) -> Vec<(Id, Option<[i32; 4]>)> {
        let mut out: Vec<(Id, Option<[i32; 4]>)> = self
            .items
            .iter()
            .filter(|(_, r)| r.walked == self.walk_serial)
            .map(|(id, r)| {
                (
                    *id,
                    r.scissor.map(|c| {
                        [
                            c[0] as i32,
                            c[1] as i32,
                            (c[0] + c[2]) as i32,
                            (c[1] + c[3]) as i32,
                        ]
                    }),
                )
            })
            .collect();
        out.sort_by_key(|(id, _)| *id);
        out
    }

    /// After a lost and restored context: re-send every array and every resident texture.
    /// G7l: the objects this applier retains, `[items, non-root canvases, resident textures,
    /// resident meshes, resident shaders, resident materials]` (the GSW receiver's analogue of
    /// the RIDs a native applier owns, for a reconnect's dispose evidence).
    pub fn retained(&self) -> [usize; 6] {
        let (shaders, materials) = self.material_residency.resident_counts();
        [
            self.items.len(),
            self.canvases.values().filter(|c| !c.root).count(),
            self.resident.len(),
            self.meshes.resident_count(),
            shaders,
            materials,
        ]
    }

    /// G7k: the payload hashes of the resident textures only (what a GL adapter holds as texture
    /// objects). A texture whose payload was never provided contributes none.
    pub fn resident_texture_hashes(&self) -> impl Iterator<Item = crate::state::Hash> + '_ {
        self.resident.values().filter_map(|r| r.hash)
    }

    /// G7k (Q10 soak): every payload hash the retained state currently draws from -- resident
    /// textures, meshes and particle programs. Particle descriptions need the original source
    /// even after linking, since a missing source would suspend the simulation.
    pub fn referenced_payload_hashes(&self) -> std::collections::HashSet<crate::state::Hash> {
        let mut out: std::collections::HashSet<crate::state::Hash> =
            self.resident.values().filter_map(|r| r.hash).collect();
        out.extend(self.meshes.resident_hashes());
        out.extend(
            self.names
                .particle_payloads
                .iter()
                .filter_map(|&(h, precise)| (!precise).then_some(h)),
        );
        // FRZ-HOOK sabotage `frozen-sweeps`: the retention sweep drops the held subtree's payloads
        // even though its records still draw from them (they stay resident, but are not reported).
        if self.ov_sabotage.frozen_sweeps && !self.frozen.is_empty() {
            let (tex, mesh) = self.compute_frozen_resources();
            for t in &tex {
                if let Some(h) = self.resident.get(t).and_then(|r| r.hash) {
                    out.remove(&h);
                }
            }
            let dropped: std::collections::HashSet<crate::state::Hash> = mesh
                .iter()
                .flat_map(|m| self.meshes.resident_hashes_of(*m))
                .collect();
            out.retain(|h| !dropped.contains(h));
        }
        out
    }

    /// MRA diagnostics (`rs-core-check material-diff`): the shader/material residency, whose
    /// `full_walk` (the oracle) and `skip_changed` (the `mra-skip-changed` sabotage) the tool sets.
    pub fn material_residency_mut(&mut self) -> &mut material_residency::MaterialResidency {
        &mut self.material_residency
    }

    /// PH2 diagnostics (`rs-core-check client-diff`): the named-texture bookkeeping, whose
    /// `always_rebuild_materials` (the oracle of its material fast path) the tool sets.
    pub fn names_mut(&mut self) -> &mut residency::Names {
        &mut self.names
    }

    /// MRA diagnostics: the shader/material residency, to compare two appliers'.
    pub fn material_residency(&self) -> &material_residency::MaterialResidency {
        &self.material_residency
    }

    /// G7o2 diagnostics (`rs-core-check walk-diff`): a digest of what the packed list paints, in
    /// paint order and independent of where vertices, rows and indices sit in their buffers: per
    /// draw its state (binding values for an item-space program, the scissor only when it
    /// scissors) and every index's vertex with its item row.
    pub fn paint_digest(&self) -> crate::state::Hash {
        use sha2::{Digest, Sha256};
        let l = &self.list;
        let mut h = Sha256::new();
        for d in &l.draws {
            let scissor = if d.flags & DRAW_SCISSOR != 0 {
                d.scissor
            } else {
                [0; 4]
            };
            h.update(format!(
                "draw {} {} {} {} {:?} {} {:?}\n",
                d.texture, d.sampler, d.blend, d.flags, scissor, d.index_count, d.msdf
            ));
            if d.program != BUILTIN_PROGRAM {
                h.update(format!("{:?}\n", l.bindings.get(d.program as usize - 1)));
            }
            for &i in &l.indices[d.first_index as usize..(d.first_index + d.index_count) as usize] {
                let v = &l.vertices[i as usize];
                let row = l.items.get(v.item as usize);
                h.update(format!("{:?} {:?} {:?} {:?}\n", v.pos, v.uv, v.color, row));
            }
        }
        // P3-ST, CG3: the back-buffer operations (none before /10 or a screen reader).
        for o in &l.screen_ops {
            h.update(format!("screen-op {o:?}\n"));
        }
        let mut out = [0u8; 32];
        out.copy_from_slice(&h.finalize());
        crate::state::Hash(out)
    }

    /// G7u (D14, D29): the resident textures' payload hashes the store no longer holds, sorted,
    /// which an in-place context restore must refetch before [`Self::context_restored`] can
    /// re-upload them (it skips a texture whose pixels are gone).
    pub fn restore_missing(&self, payloads: &PayloadStore) -> Vec<crate::state::Hash> {
        let mut out: Vec<crate::state::Hash> = self
            .resident
            .values()
            .filter_map(|r| r.hash)
            .filter(|h| !payloads.has_pixels(h))
            .collect();
        out.sort_unstable();
        out.dedup();
        out
    }

    /// The source geometry of a resident UASTC payload. The transcode preserves its dimensions
    /// and mipmap flag. The last accepted texture table may already refer to a different payload.
    pub fn restore_ktx2_shape(&self, hash: Hash) -> Option<(i64, i64, bool)> {
        self.resident
            .values()
            .find(|r| r.uastc && r.hash == Some(hash))
            .map(|r| (i64::from(r.width), i64::from(r.height), r.mipmaps))
    }

    /// After `context_restored`, the first live surface sampling a later restore pass.
    /// Such a redraw cannot reconstruct the previous-frame pixels that normal replay samples.
    pub fn restore_forward_sampler(&self) -> Option<Id> {
        let set = self.surfaces.as_ref()?;
        let position: std::collections::BTreeMap<Id, usize> = set.passes().enumerate()
            .map(|(k, (list, _))| (list.target.surface as Id, k)).collect();
        let mut sampled = Vec::new();
        for (list, _) in set.passes() {
            let id = list.target.surface as Id;
            let a = set.applier(id)?;
            surfaces::sampled(list, &a.surface_aliases, &mut sampled);
            if sampled.iter().any(|s| position.get(s).is_some_and(|k| *k > position[&id])) {
                return Some(id);
            }
        }
        None
    }

    pub fn context_restored(&mut self, payloads: &PayloadStore) {
        if !self.static_cache.is_empty() {
            self.invalidate_all_static(static_cache::InvalidationReason::ContextRestored);
        }
        let logical_sizes = self.list.texture_sizes.clone();
        self.forget_levels_on_gpu();
        self.list.dirty.all = true;
        self.list.dirty.draws = true;
        for (id, r) in &self.resident {
            if r.kind == TextureKind::Placeholder {
                self.list
                    .upload_texture(*id, 4, 4, &residency::placeholder_checker());
            }
        }
        // render-stream/16: the surface aliases, and every surface pass from scratch.
        let mut aliases: Vec<(Id, Id)> = self.surface_aliases.iter().map(|(t, v)| (*t, *v)).collect();
        aliases.sort_unstable();
        for (t, v) in aliases {
            self.list.alias_surface(t, v as u32);
        }
        for bake in self.static_render.bakes.values() {
            self.list.alias_surface(bake.texture, bake.surface);
        }
        let ids: Vec<(Id, crate::state::Hash)> = self
            .resident
            .iter()
            .filter_map(|(id, r)| r.hash.map(|h| (*id, h)))
            .collect();
        for (id, hash) in ids {
            if let Some(px) = payloads.textures.get(&hash).filter(|_| payloads.has_pixels(&hash)) {
                self.uploaded_hashes.insert(hash);
                upload_pixels(&mut self.list, id, px, self.sabotage.arena_upload);
            } else if let Some(r) = self.resident.get_mut(&id) {
                // Not on the GPU any more: nothing it draws may hide what lies beneath.
                r.opacity = None;
            }
        }
        for p in self.preview_gpu.values() {
            self.list.upload_texture(p.id, p.preview.width, p.preview.height, &p.preview.rgba);
        }
        for (id, [w, h]) in logical_sizes {
            self.list.set_texture_size(id, w, h);
        }
        if let Some(mut set) = self.surfaces.take() {
            let refused = set.restore_with_limit(Some(self));
            self.surfaces = Some(set);
            if refused != 0 {
                self.note(ApplyShortcut::ViewportTooLarge.as_str(), refused);
            }
        }
        // A cover whose pixels could not be re-uploaded no longer hides anything.
        if self.request_cover(false) {
            self.expected_calls = Some(self.list.merged_draw_count() as u32);
        }
    }

}

#[cfg(test)]
mod cg3_tests;
#[cfg(test)]
mod g7t_tests;
#[cfg(test)]
mod i1_tests;
#[cfg(test)]
mod i4_tests;
#[cfg(test)]
mod ordering_model;
#[cfg(test)]
mod pm3_tests;
#[cfg(test)]
mod pm6b_tests;
#[cfg(test)]
mod uit_tests;
#[cfg(test)]
mod tests;
#[cfg(test)]
mod ph2_tests;
#[cfg(test)]
mod window_tests;
#[cfg(test)]
mod w11c_tests;
#[cfg(test)]
mod override_tests;
#[cfg(test)]
mod deferred_tests;
#[cfg(test)]
mod astc_tests;
#[cfg(test)]
mod astc4096_tests;
#[cfg(test)]
mod rm_tests;
#[cfg(test)]
mod pick_tree_tests;
#[cfg(test)]
mod gap2_rx_tests;
#[cfg(test)]
mod loading_preview_tests;
#[cfg(test)]
mod size_override_tests;
#[cfg(test)]
mod release_tests;
#[cfg(test)]
mod surface_tests;
#[cfg(test)]
mod once_late_tests;

#[cfg(test)]
mod tween_tests;

/// G8kp: one texture's upload: RGBA8 pixels, or a `block` variant's level 0 in a format the list
/// carries. A block format the list cannot carry would have
/// been refused by D3 (no gpu family names it), so it never reaches here; if one does, the texture
/// is left undefined rather than drawn from the wrong bytes.
/// D6 (G8ku; G8kb in the browser applier): the resident payload `keep` holds for entry `t` instead
/// of D3's choice, or None (under `upgrade`, after a content change, or when nothing is resident).
fn kept_hash(
    delivery: &crate::delivery::DeliveryPrefs,
    r: &residency::Resident,
    t: &crate::state::Texture,
) -> Option<Hash> {
    let h = r.hash?;
    (r.kind == TextureKind::Image && delivery.keeps(t, h, r.version)).then_some(h)
}

/// GLJ: the upload shares the payload store's own bytes (no copy into the draw list's arena), so a
/// first apply that uploads every texture at once adds no second copy of the texture set to the
/// heap; `arena` (the `arena-upload` sabotage) copies them, as before GLJ.
fn upload_pixels(list: &mut DrawList, id: Id, px: &TexturePixels, arena: bool) {
    if let Some(half) = &px.half {
        // P3-CK: RGBA16F, as GLES3 keeps a half-float image.
        if arena {
            list.upload_half_texture(id, px.width, px.height, half);
        } else {
            list.upload_half_texture_shared(id, px.width, px.height, half.clone());
        }
        return;
    }
    match &px.compressed {
        None if arena => list.upload_texture(id, px.width, px.height, &px.rgba),
        None => list.upload_texture_shared(id, px.width, px.height, px.rgba.clone()),
        Some(level0) => {
            if let Some(format) = gsw_canvas_draw_list::CompressedFormat::from_godot(&px.format) {
                if arena {
                    list.upload_compressed_texture(id, px.width, px.height, format, level0);
                } else {
                    list.upload_compressed_texture_shared(
                        id,
                        px.width,
                        px.height,
                        format,
                        level0.clone(),
                    );
                }
            }
        }
    }
}

#[cfg(test)]
mod static_shader_tests;

#[cfg(test)]
mod accept_names_tests;
#[cfg(test)]
mod globals_tests;
#[cfg(test)]
mod maps_tests;
#[cfg(test)]
mod lighting_tests;
#[cfg(test)]
mod mips_tests;
#[cfg(test)]
mod mips_sampling_tests;
#[cfg(test)]
mod root_view_tests;

#[cfg(test)]
mod material_tween_tests;

#[cfg(test)]
mod occlusion_tests;

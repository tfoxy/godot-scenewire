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
mod cover;
pub mod dynamic;
mod flipbook;
pub mod geom;
pub mod lower;
mod loading_previews;
pub mod material_residency;
pub mod meshes;
pub mod multimesh;
pub mod occlusion;
pub mod overrides;
pub mod particles;
pub mod payloads;
pub mod pick_snapshot;
pub mod programs;
pub mod residency;
pub mod retention;
pub mod static_cache;
#[cfg(test)]
mod static_cache_tests;
mod static_render;
pub mod surfaces;
pub mod time;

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

/// G7o2: the applier's id-keyed maps hash with the validator's [`IdHasher`] (SipHash was a few
/// per cent of a walk); nothing depends on their iteration order. G7o3: the mesh residency and
/// the texture names too.
pub(crate) type IdMap<V> = HashMap<Id, V, BuildHasherDefault<crate::validate::IdHasher>>;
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
#[derive(Clone, Copy, PartialEq, Eq, Hash, Debug)]
pub struct BindingKey {
    pub material: Id,
    pub canvas: Id,
    pub item: Option<Id>,
    pub hash: Hash,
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
            ApplyShortcut::ViewportAccumulation => "viewport-accumulation",
            ApplyShortcut::ViewportFeedback => "viewport-feedback",
            ApplyShortcut::ViewportTooLarge => "viewport-too-large",
            ApplyShortcut::ViewportOrder => "viewport-order",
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

/// The texture sizes a lowering read (id, drawable size and mipmaps).
type TexSizes = Vec<(Id, Option<(u32, u32, bool)>)>;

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
    /// Listings made since the last rebuild.
    entries: usize,
    /// Textures upserted or removed by transactions whose dependency pass did not run (no
    /// texture resized and no mesh, multimesh or particles changed): the full scan would have
    /// compared their sizes at the next pass that runs, so the index pass does too.
    pending_tex: Vec<Id>,
}

impl DepIndex {
    /// List `id` under each dependency of `new` that `old` (its previous lowering) did not read.
    fn note(&mut self, id: Id, old: Option<&ItemRec>, new: (&Lowered, &TexSizes, &[(Id, i64)])) {
        let (lowered, tex_sizes, mesh_versions) = new;
        for (t, _) in tex_sizes {
            if !old.is_some_and(|o| o.tex_sizes.iter().any(|(u, _)| u == t)) {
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
            self.note(id, None, (&rec.lowered, &rec.tex_sizes, &rec.mesh_versions));
        }
    }
}

struct ItemRec {
    row: u32,
    content_version: i64,
    /// Whether the held item had commands (canvas groups distinguish empty command lists).
    has_commands: bool,
    lowered: Lowered,
    vstart: u32,
    vcap: u32,
    key: StructKey,
    xform: [f32; 6],
    modulate: [f32; 4],
    self_modulate: [f32; 4],
    /// Texture sizes and mesh versions the lowering used.
    tex_sizes: TexSizes,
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
    /// CG3: a `fit_empty` owner without commands draws the rect Godot synthesizes for it
    /// (`CANVAS_RECT_IS_GROUP`), from [`Applier::group_quads`].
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
    tex_sizes: TexSizes,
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
    items: IdMap<ItemRec>,
    free_rows: Vec<u32>,
    /// Resident textures, native semantics (`residency`); the GPU holds the `ok` images.
    resident: IdMap<residency::Resident>,
    /// Uploads awaiting a successful draw (including context restoration).
    pub uploaded_hashes: HashSet<Hash, payloads::HashBuild>,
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
    /// or while an equal-version UASTC upgrade is deferred.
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
    /// CG3: the four vertices of each `fit_empty` owner's synthesized rect: their first index in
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
    /// A payload reached the store after an apply that went without it (deferred, restored): the
    /// next apply rebuilds every surface applier (they keep no deferred set of their own).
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

impl TableView<'_> {
    /// An `ok` image with pixels, or an `ok` placeholder: how it draws.
    fn drawable(&self, t: &crate::state::Texture) -> lower::TexDraw {
        use lower::TexDraw;
        match (t.status, t.kind) {
            (EntryStatus::Freed, _) => TexDraw::White,
            (EntryStatus::Unsupported, _) => TexDraw::Skip,
            (EntryStatus::Ok, TextureKind::Placeholder) => TexDraw::Sized(4, 4, false),
            (EntryStatus::Ok, TextureKind::Image) => match self
                .kept
                .get(&t.id)
                .copied()
                .or_else(|| self.delivery.select(t).map(|s| s.hash))
            {
                Some(h) if self.payloads.textures.contains_key(&h) => {
                    // render-stream-15.md "Size override": Godot draws at the logical size
                    // (GLES3 texture_set_size_override sets width/height, the allocation keeps
                    // its own), so region UVs, nine-patch and TEXTURE_PIXEL_SIZE follow it; the
                    // payload and its upload keep the entry's width/height.
                    let [w, h] = t.logical_size();
                    TexDraw::Sized(w as u32, h as u32, t.mipmaps)
                }
                _ if self.loading_placeholder == LoadingPlaceholder::Preview
                    && t.hash.is_some_and(|h| self.previews.contains_key(&(h, None, t.logical_size().map(|n| n.max(1) as u32)))) => {
                    let [w, h] = t.logical_size();
                    TexDraw::Sized(w as u32, h as u32, false)
                }
                _ => TexDraw::Skip,
            },
            (EntryStatus::Ok, TextureKind::Canvas) => TexDraw::Skip,
            // render-stream-16.md, viewport-surfaces-design.md Q5: a viewport's render target
            // draws at the viewport's size (Godot's render-target texture; never mipmapped), its
            // texels the surface pass's, or transparent until one ran. A proxy draws its target,
            // one hop (Godot refuses a proxy of a proxy).
            (EntryStatus::Ok, TextureKind::Viewport) => viewport_draw(self.state, t),
            (EntryStatus::Ok, TextureKind::Proxy) => match t.target.and_then(|g| self.state.textures.get(&g)) {
                Some(g) if g.kind == TextureKind::Proxy => TexDraw::Skip,
                Some(g) if g.kind == TextureKind::Canvas => TexDraw::Skip,
                Some(g) => self.drawable(g),
                None => TexDraw::Skip,
            },
        }
    }
}

/// How an `ok` `viewport` texture draws: at its viewport's size (at least 1x1), or not at all
/// when the table no longer holds the viewport.
fn viewport_draw(state: &ResolvedState, t: &crate::state::Texture) -> lower::TexDraw {
    match t.viewport.and_then(|v| state.viewports.get(&v)) {
        Some(vp) => lower::TexDraw::Sized(vp.size[0].max(1) as u32, vp.size[1].max(1) as u32, false),
        None => lower::TexDraw::Skip,
    }
}

/// The texture a draw of wire texture `t` binds (render-stream/16): an `ok` proxy's target, one
/// hop; anything else itself.
fn proxy_hop(state: &ResolvedState, t: Id) -> Id {
    match state.textures.get(&t) {
        Some(e) if e.kind == TextureKind::Proxy && e.status == EntryStatus::Ok => {
            e.target.unwrap_or(t)
        }
        _ => t,
    }
}

/// Resolve only a named image payload, preserving unset, freed and unsupported whites.
/// Return its id so binding invalidation also follows CanvasTexture/proxy dependencies.
fn pending_image(
    state: &ResolvedState,
    id: Id,
    delivery: &crate::delivery::DeliveryPrefs,
    kept: &HashMap<Id, Hash, payloads::HashBuild>,
    payloads: &PayloadStore,
) -> Option<Id> {
    let mut t = state.textures.get(&id)?;
    if t.status != EntryStatus::Ok {
        return None;
    }
    if t.kind == TextureKind::Canvas {
        t = state.textures.get(&t.canvas.as_ref()?.diffuse?)?;
        if t.status != EntryStatus::Ok {
            return None;
        }
    }
    if t.kind == TextureKind::Proxy {
        t = state.textures.get(&t.target?)?;
    }
    if t.status != EntryStatus::Ok || t.kind != TextureKind::Image {
        return None;
    }
    let hash = kept
        .get(&t.id)
        .copied()
        .or_else(|| delivery.select(t).map(|s| s.hash))?;
    // A released entry keeps its metadata while its pixels are fetched again: still pending.
    (!payloads.has_pixels(&hash)).then_some(t.id)
}

/// Whether a resident texture of `kind` can be bound by a draw: an image or placeholder on the
/// GPU, or (render-stream/16) a viewport's surface alias.
fn bindable(kind: TextureKind) -> bool {
    matches!(
        kind,
        TextureKind::Image | TextureKind::Placeholder | TextureKind::Viewport
    )
}

impl TableView<'_> {
    /// PM3: a multimesh's floats when GLES3 would draw it (`ok`, `TRANSFORM_2D`, a mesh set) and
    /// the store holds its whole buffer.
    fn mm_floats(&self, m: &crate::state::Multimesh) -> Option<&[f32]> {
        if m.status != EntryStatus::Ok
            || m.format != crate::state::MultimeshFormat::D2
            || m.mesh.is_none()
        {
            return None;
        }
        let want = m.instances.max(0) as usize * m.stride() as usize;
        self.payloads
            .multimeshes
            .get(m.id)
            .map(|b| &b.floats[..])
            .filter(|f| f.len() == want)
    }

    /// PM3: what an `add_multimesh` lowering read of `m`, but its floats.
    fn mm_key(&self, m: &crate::state::Multimesh, drawable: bool) -> u64 {
        use std::hash::{Hash as _, Hasher as _};
        let mut h = std::collections::hash_map::DefaultHasher::new();
        (
            drawable,
            m.status.as_str(),
            m.mesh,
            m.instances,
            m.visible,
            m.colors,
            m.custom,
        )
            .hash(&mut h);
        for v in m.custom_aabb.unwrap_or([0.0; 6]) {
            h.write_u32(v.to_bits());
        }
        h.finish()
    }
}

impl lower::Tables for TableView<'_> {
    fn region_preview(&self, wire: Id, source: [f32; 4]) -> Option<(Id, [u32; 2], crate::meta::PreviewRegion)> {
        if self.loading_placeholder != LoadingPlaceholder::Preview { return None; }
        let id = loading_previews::image_id(self.state, wire)?;
        if pending_image(self.state, wire, self.delivery, self.kept, self.payloads).is_none() { return None; }
        let t = self.state.textures.get(&id)?;
        let size = t.logical_size().map(|n| n.max(1) as u32);
        let key = crate::meta::preview_region_key(source.map(f64::from), size)?;
        let p = self.previews.get(&(t.hash?, Some(key), size))?;
        Some((p.id, size, key))
    }

    fn texture_draw(&self, id: Id) -> lower::TexDraw {
        use lower::TexDraw;
        let Some(t) = self.state.textures.get(&id) else {
            return TexDraw::Skip;
        };
        if t.kind == TextureKind::Canvas && t.status == EntryStatus::Ok {
            // A canvas texture draws its diffuse; RID() (unset, freed, not drawable) is white.
            return match t
                .canvas
                .as_ref()
                .and_then(|c| c.diffuse)
                .and_then(|d| self.state.textures.get(&d))
            {
                Some(d) if d.kind != TextureKind::Canvas => match self.drawable(d) {
                    TexDraw::Skip
                        if self.loading_placeholder != LoadingPlaceholder::White
                            && pending_image(
                                self.state,
                                d.id,
                                self.delivery,
                                self.kept,
                                self.payloads,
                            )
                            .is_some() =>
                    {
                        TexDraw::Skip
                    }
                    TexDraw::Skip => TexDraw::White,
                    other => other,
                },
                _ => TexDraw::White,
            };
        }
        self.drawable(t)
    }
    fn mesh(&self, id: Id) -> Option<(Vec<&MeshGeometry>, Rect)> {
        let m = self.state.meshes.get(&id)?;
        if m.status != EntryStatus::Ok {
            return None;
        }
        // The resident surfaces (G7t: native residency, so the mesh sabotages act on pixels).
        let (surfaces, custom) = self.meshes.drawn(id, self.payloads)?;
        let mut aabb: Option<[f32; 6]> = None;
        for g in &surfaces {
            // MeshStorage::mesh_get_aabb: the surfaces' AABBs merged (AABB::merge).
            aabb = Some(match aabb {
                None => g.aabb,
                Some(a) => {
                    let lo = [
                        a[0].min(g.aabb[0]),
                        a[1].min(g.aabb[1]),
                        a[2].min(g.aabb[2]),
                    ];
                    let hi = [
                        (a[0] + a[3]).max(g.aabb[0] + g.aabb[3]),
                        (a[1] + a[4]).max(g.aabb[1] + g.aabb[4]),
                        (a[2] + a[5]).max(g.aabb[2] + g.aabb[5]),
                    ];
                    [
                        lo[0],
                        lo[1],
                        lo[2],
                        hi[0] - lo[0],
                        hi[1] - lo[1],
                        hi[2] - lo[2],
                    ]
                }
            });
        }
        let c = custom;
        let rect = if c.iter().any(|v| *v != 0.0) {
            [c[0], c[1], c[3], c[4]]
        } else {
            let a = aabb.unwrap_or([0.0; 6]);
            [a[0], a[1], a[3], a[4]]
        };
        Some((surfaces, rect))
    }
    fn multimesh_key(&self, id: Id) -> Option<u64> {
        let m = self.state.multimeshes.get(&id)?;
        Some(self.mm_key(m, self.mm_floats(m).is_some()))
    }
    fn multimesh(&self, id: Id) -> Option<lower::MultimeshDraw> {
        let m = self.state.multimeshes.get(&id)?;
        let stride = m.stride() as usize;
        let count = m.drawn_instances().max(0) as usize;
        let floats = self.mm_floats(m);
        let drawable = floats.is_some();
        let mesh = m.mesh.filter(|_| drawable);
        let custom = m.custom_aabb.unwrap_or([0.0; 6]);
        let rect = if custom.iter().any(|v| *v != 0.0) {
            [custom[0], custom[1], custom[3], custom[4]]
        } else {
            // _multimesh_re_create_aabb over the drawn instances: each instance's transform of
            // the mesh's AABB, merged (AABB() when none).
            let mesh_rect = mesh.and_then(|mid| self.mesh(mid)).map(|(_, r)| r);
            let mut out: Option<Rect> = None;
            if let (Some(f), Some(r)) = (floats, mesh_rect) {
                for i in 0..count {
                    let d = &f[i * stride..i * stride + 8];
                    let t: Xform = [d[0], d[4], d[1], d[5], d[3], d[7]];
                    let b = geom::xform_rect(&t, &r);
                    out = Some(match out {
                        Some(a) => geom::merge(&a, &b),
                        None => b,
                    });
                }
            }
            out.unwrap_or([0.0; 4])
        };
        Some(lower::MultimeshDraw {
            mesh,
            count: if drawable { count as u32 } else { 0 },
            rect,
            key: self.mm_key(m, drawable),
        })
    }
    fn particles(&self, id: Id) -> Option<lower::MultimeshDraw> {
        use std::hash::{Hash as _, Hasher as _};
        let p = self.state.particles.get(&id)?;
        let mesh = particles_mesh(self.state, id);
        let amount = p.amount.max(0) as usize;
        let drawable = p.status == EntryStatus::Ok
            && p.mode == crate::state::ParticlesMode::D2
            && mesh.is_some()
            && self
                .payloads
                .particles
                .get(id)
                .is_some_and(|b| b.floats.len() == amount * particles::PT_INSTANCE_FLOATS);
        let aabb = p.floats.as_ref().map(|f| f.custom_aabb).unwrap_or([0.0; 6]);
        let rect = [aabb[0], aabb[1], aabb[3], aabb[4]];
        let mut h = std::collections::hash_map::DefaultHasher::new();
        (drawable, p.status.as_str(), mesh, p.amount).hash(&mut h);
        for v in rect {
            v.to_bits().hash(&mut h);
        }
        Some(lower::MultimeshDraw {
            mesh: mesh.filter(|_| drawable),
            count: if drawable { amount as u32 } else { 0 },
            rect,
            key: h.finish(),
        })
    }
}

/// PM6b: an emitter's first draw pass mesh (GLES3 draws `particles_get_draw_pass_mesh(p, 0)`).
fn particles_mesh(state: &ResolvedState, id: Id) -> Option<Id> {
    state
        .particles
        .get(&id)
        .and_then(|p| p.draw_passes.first().copied().flatten())
}

/// A canvas's modulate (white under the `ignore-canvas-modulate` sabotage for the root canvas,
/// which is the only canvas the native receiver's `canvas_set_modulate` skip touches).
/// MRA: [`programs::param`] for many names over one parameter list: the first non-`nil`
/// parameter of each name, from a table built once when the list is long.
struct ParamIndex<'p> {
    params: &'p [Param],
    map: Option<HashMap<&'p str, &'p Param>>,
}

impl<'p> ParamIndex<'p> {
    fn new(params: &'p [Param]) -> Self {
        let map = (params.len() > 8).then(|| {
            let mut m: HashMap<&'p str, &'p Param> = HashMap::with_capacity(params.len());
            for p in params {
                if p.value != crate::state::ParamValue::Nil {
                    m.entry(&*p.name).or_insert(p);
                }
            }
            m
        });
        ParamIndex { params, map }
    }

    fn get(&self, name: &str) -> Option<&'p Param> {
        match &self.map {
            Some(m) => m.get(name).copied(),
            None => programs::param(self.params, name),
        }
    }
}

fn canvas_modulate(state: &ResolvedState, canvas: Id, ignore_root: bool) -> [f32; 4] {
    match state.canvases.get(&canvas) {
        Some(c) if c.root && ignore_root => WHITE,
        Some(c) => c.modulate,
        None => WHITE,
    }
}

/// G7o4: an item's row flags: [`ITEM_UNTEXTURED`] when every draw of its lowering is white and
/// not MSDF (so the builtin program draws it as the white texel whatever texture is bound).
fn row_flags(lowered: &Lowered) -> u32 {
    if !lowered.draws.is_empty()
        && lowered
            .draws
            .iter()
            .all(|d| d.tex == TexRef::White && d.msdf.is_none())
    {
        ITEM_UNTEXTURED
    } else {
        0
    }
}

fn mul4(a: [f32; 4], b: [f32; 4]) -> [f32; 4] {
    [a[0] * b[0], a[1] * b[1], a[2] * b[2], a[3] * b[3]]
}

const WHITE: [f32; 4] = [1.0; 4];
const Z_MIN: i64 = -4096;
const Z_MAX: i64 = 4096;

fn absolute_z(parent_z: i64, it: &Item) -> i64 {
    if it.z_relative {
        (parent_z + it.z_index).clamp(Z_MIN, Z_MAX)
    } else {
        it.z_index
    }
}

fn sampler_bits(filter: Filter, repeat: Repeat, force_repeat: bool) -> u32 {
    let linear = matches!(
        filter,
        Filter::Linear | Filter::LinearMipmaps | Filter::LinearMipmapsAnisotropic
    );
    let wrap = if force_repeat {
        Sampler::REPEAT
    } else {
        match repeat {
            Repeat::Enabled => Sampler::REPEAT,
            Repeat::Mirror => Sampler::MIRROR,
            _ => Sampler::CLAMP,
        }
    };
    (if linear { Sampler::LINEAR } else { 0 }) | wrap
}

/// Resolves material state once for the walk and single-item proofs. Diagnostics are returned
/// separately so a read-only proof cannot change applier bookkeeping.
fn resolve_material(
    state: &ResolvedState,
    material: Option<Id>,
    sabotage: &ApplySabotage,
    programs: &HashMap<Hash, ProgramEntry, payloads::HashBuild>,
    deferred: &HashSet<Hash, payloads::HashBuild>,
    linking: &HashSet<Hash, payloads::HashBuild>,
) -> (MaterialEff, Option<ApplyShortcut>) {
    let mut note = None;
    let eff = (|| {
        if sabotage.ignore_material {
            return NO_MATERIAL;
        }
        let Some(mid) = material else {
            return NO_MATERIAL;
        };
        let Some(m) = state.materials.get(&mid) else {
            return NO_MATERIAL;
        };
        let shader = m.shader.and_then(|sid| state.shaders.get(&sid));
        let reads_screen = shader.is_some_and(|s| s.uses.contains(&ShaderUse::ScreenTexture));
        if m.status != EntryStatus::Ok {
            note = Some(ApplyShortcut::MaterialUnsupportedDefault);
            return refused(reads_screen);
        }
        let Some(s) = shader else {
            return NO_MATERIAL;
        };
        if s.status != EntryStatus::Ok {
            note = Some(ApplyShortcut::MaterialUnsupportedDefault);
            return refused(reads_screen);
        }
        // A shader drawn by its program (custom, or a `particles_animation` template) whose code
        // a live client deferred (still loading, or unavailable) and that has no program: the
        // owner's own draws (and every user inheriting the material) are omitted until the code
        // arrives and compiles; descendants with their own material, and the traversal, stay.
        // A program still linking omits the same draws until it is registered.
        if !deferred.is_empty() || !linking.is_empty() {
            if let Some(h) = s.hash {
                let by_program = s
                    .builtin
                    .as_ref()
                    .is_none_or(|b| b.particles_animation && !sabotage.no_flipbook);
                if by_program
                    && (deferred.contains(&h) || linking.contains(&h))
                    && !programs.contains_key(&h)
                {
                    let why = if deferred.contains(&h) {
                        ApplyShortcut::ShaderUnavailable
                    } else {
                        ApplyShortcut::ShaderLinking
                    };
                    note = Some(why);
                    return MaterialEff {
                        skip: true,
                        ..NO_MATERIAL
                    };
                }
            }
        }
        let blend_of = |b: BlendMode| match b {
            BlendMode::Mix => Blend::Mix,
            BlendMode::Add => Blend::Add,
            BlendMode::Sub => Blend::Sub,
            BlendMode::Mul => Blend::Mul,
            BlendMode::PremulAlpha => Blend::PremulAlpha,
            BlendMode::Disabled => Blend::Disabled,
        };
        // PM3: a `particles_animation` template draws as its item-space program once one is
        // defined (the flipbook is its vertex() over INSTANCE_CUSTOM.z); until then, or when
        // refused, as the builtin it names.
        let flipbook = !sabotage.no_flipbook
            && s.builtin.as_ref().is_some_and(|b| b.particles_animation)
            && s.hash
                .is_some_and(|h| matches!(programs.get(&h), Some(ProgramEntry::Ready(_))));
        if let (Some(b), false) = (&s.builtin, flipbook) {
            return MaterialEff {
                blend: blend_of(b.blend_mode),
                unshaded: b.light_mode == LightMode::Unshaded,
                light_only: b.light_mode == LightMode::LightOnly,
                program: None,
                screen: None,
                skip: false,
            };
        }
        // G7s: a custom shader draws as its item-space program; a refused one (transpile,
        // compile, or withheld code without a library) as no material, like the native
        // receiver's shaderless material; one the adapter never registered with the builtin
        // program (`slice-shader-builtin`, typed `gsw-shader-builtin`).
        match s.hash.and_then(|h| programs.get(&h).map(|e| (h, e))) {
            Some((hash, ProgramEntry::Ready(info))) => MaterialEff {
                blend: blend_of(info.blend),
                unshaded: info.light == LightMode::Unshaded,
                light_only: info.light == LightMode::LightOnly,
                program: Some((mid, hash)),
                // The wire's `uses` decides whether GLES3 copies here; the code says if with mips.
                screen: reads_screen.then(|| info.screen.unwrap_or(false)),
                skip: false,
            },
            Some((_, ProgramEntry::Refused { .. })) => refused(reads_screen),
            None => {
                note = Some(ApplyShortcut::ShaderBuiltin);
                refused(reads_screen)
            }
        }
    })();
    (eff, note)
}

impl Applier {
    /// Enable offline text identity. Forces assembly on census applies so changes in any
    /// atlas user's commands are reflected even when the text geometry stays cached.
    pub fn set_census_text(&mut self, enabled: bool) {
        if self.census_text != enabled {
            self.census_text = enabled;
            self.force_walk = true;
            if !enabled {
                for rec in self.items.values_mut() {
                    for d in &mut rec.lowered.draws {
                        if d.text == lower::TextKind::Glyph {
                            d.text = lower::TextKind::None;
                        }
                    }
                }
            }
        }
    }

    /// Read-only advisory image store; full payload delivery remains unchanged.
    pub fn loading_preview(&self, hash: &Hash) -> Option<&crate::meta::LoadingPreview> {
        self.loading_preview_region(hash, None)
    }

    /// Lookup an exact region key, or the page when `region` is `None`.
    pub fn loading_preview_region(&self, hash: &Hash, region: Option<crate::meta::PreviewRegion>) -> Option<&crate::meta::LoadingPreview> {
        self.loading_previews.get(&(*hash, region)).map(std::sync::Arc::as_ref)
    }

    /// Changes on insertion, replacement or removal, independently of drawing.
    pub fn loading_preview_revision(&self) -> u64 {
        self.loading_preview_revision
    }

    /// Call after accepting a preview, transaction or unhint, even before the next draw.
    /// The same validator tracks name removals for the lifetime of this preview store.
    pub fn accept_loading_previews(&mut self, v: &crate::validate::Validator, accepted: crate::validate::Accepted) {
        if let crate::validate::Accepted::LoadingPreview { .. } = accepted {
            let p = v.loading_preview().expect("accepted preview");
            self.loading_previews.insert((p.hash, p.region), std::sync::Arc::new(p.clone()));
            // Check the new entry on the next prune even if the validator removed no names.
            self.loading_previews_pruned_at = None;
            self.loading_preview_revision = self.loading_preview_revision.wrapping_add(1);
        }
        if matches!(accepted, crate::validate::Accepted::Transaction | crate::validate::Accepted::ResourceUnhint { .. }) {
            self.prune_loading_previews(v);
        }
    }

    /// Carry advisory CPU pixels across a rebuild, independently of GPU residency.
    /// Prune against current names because the old applier may predate accepted transactions.
    pub fn inherit_loading_previews(&mut self, old: &mut Applier, v: &crate::validate::Validator) {
        self.carry_loading_previews(old);
        self.prune_loading_previews(v);
    }

    fn carry_loading_previews(&mut self, old: &mut Applier) {
        self.loading_previews = std::mem::take(&mut old.loading_previews);
        self.loading_preview_revision = old.loading_preview_revision;
        self.loading_previews_pruned_at = None;
    }

    fn prune_loading_previews(&mut self, v: &crate::validate::Validator) {
        let removals = v.preview_name_removals();
        if self.loading_previews_pruned_at == Some(removals) {
            return;
        }
        self.loading_previews_pruned_at = Some(removals);
        if !self.loading_previews.is_empty() {
            let before = self.loading_previews.len();
            self.loading_previews.retain(|(h, _), _| v.preview_named(h));
            if self.loading_previews.len() != before {
                self.loading_preview_revision = self.loading_preview_revision.wrapping_add(1);
            }
        }
    }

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
            items: IdMap::default(),
            free_rows: Vec::new(),
            resident: IdMap::default(),
            uploaded_hashes: HashSet::default(),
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
            stream_version: 6,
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
            surfaces_rebuild: false,
        }
    }

    /// G7s: register what draws custom shader code `hash` (its item-space program, or a typed
    /// refusal). Takes effect at the next `apply` (with no transaction waiting, a
    /// [`Applier::revisit`]); ends a [`Applier::mark_linking`].
    pub fn set_program(&mut self, hash: Hash, entry: ProgramEntry) {
        let linked = self.linking.remove(&hash);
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
    pub fn set_viewport(&mut self, viewport: Viewport) {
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
    /// textures' and meshes' hashes. A [`PayloadStore`] budget must never evict one of these
    /// (G6s's native rule). Shaders are not a [`PayloadStore`] eviction concern here: a
    /// `render-stream-core` adapter transpiles a shader once per hash and keeps the transpiled
    /// program, not the source, resident ([`Self::pending_shaders`]).
    pub fn referenced_payload_hashes(&self) -> std::collections::HashSet<crate::state::Hash> {
        let mut out: std::collections::HashSet<crate::state::Hash> =
            self.resident.values().filter_map(|r| r.hash).collect();
        out.extend(self.meshes.resident_hashes());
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
        if let Some(set) = self.surfaces.as_mut() {
            set.context_restored();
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
        // A cover whose pixels could not be re-uploaded no longer hides anything.
        if self.request_cover(false) {
            self.expected_calls = Some(self.list.merged_draw_count() as u32);
        }
    }

    fn count_commands(&mut self, it: &Item) {
        self.stats.commands_replayed += it.commands.list.len() as u32;
        for c in &it.commands.list {
            match c {
                crate::state::Command::MsdfTextureRectRegion { .. } => {
                    self.stats.msdf_commands += 1
                }
                crate::state::Command::Mesh { .. } => self.stats.mesh_commands += 1,
                _ => {}
            }
        }
    }

    fn note(&mut self, s: &'static str, n: u64) {
        *self.shortcut_totals.entry(s).or_insert(0) += n;
    }

    fn alloc_row(&mut self) -> u32 {
        if let Some(r) = self.free_rows.pop() {
            r
        } else {
            self.list.items.push(Row::default());
            self.list.items.len() as u32 - 1
        }
    }

    /// Writes `lowered`'s vertices for `id` into its slab range (in place when it fits), returning
    /// whether the range moved.
    fn place_vertices(list: &mut DrawList, rec: &mut ItemRec, holes: &mut u32) -> bool {
        let n = rec.lowered.verts.len() as u32;
        let moved = n > rec.vcap;
        if moved {
            *holes += rec.vcap;
            rec.vstart = list.vertices.len() as u32;
            rec.vcap = n;
            list.vertices.extend_from_slice(&rec.lowered.verts);
        } else {
            let start = rec.vstart as usize;
            list.vertices[start..start + n as usize].copy_from_slice(&rec.lowered.verts);
        }
        let row = rec.row;
        for v in &mut list.vertices[rec.vstart as usize..(rec.vstart + n) as usize] {
            v.item = row;
        }
        if n > 0 {
            list.dirty.vertices.add(rec.vstart, rec.vstart + n);
        }
        moved
    }

    /// G7o4: a re-lowering that changes whether the item is untextured ([`row_flags`]) rewrites
    /// the flags of its row when the last walk wrote that row (a walk later in this apply writes
    /// the whole row again; an unwalked row is written by the walk that first visits it).
    fn sync_row_flags(list: &mut DrawList, rec: &ItemRec, walk_serial: u64, stats: &mut ApplyStats) {
        if rec.walked != walk_serial {
            return;
        }
        let flags = row_flags(&rec.lowered);
        let r = rec.row as usize;
        if list.items[r].flags != flags {
            list.items[r].flags = flags;
            list.dirty.items.add(rec.row, rec.row + 1);
            stats.rows_written += 1;
        }
    }

    /// Re-pack every item's vertices contiguously (when the slab's holes outgrow its use).
    fn compact(&mut self) {
        let mut verts = Vec::with_capacity(self.list.vertices.len() - self.vertex_holes as usize);
        let mut ids: Vec<Id> = self.items.keys().copied().collect();
        ids.sort_unstable();
        for id in ids {
            let rec = self.items.get_mut(&id).unwrap();
            let n = rec.lowered.verts.len();
            let start = rec.vstart as usize;
            let new_start = verts.len() as u32;
            verts.extend_from_slice(&self.list.vertices[start..start + n]);
            rec.vstart = new_start;
            rec.vcap = n as u32;
        }
        // CG3: the synthesized group rects keep four vertices each (the walk that follows a
        // compaction rewrites them).
        let mut owners: Vec<Id> = self.group_quads.keys().copied().collect();
        owners.sort_unstable();
        for id in owners {
            let start = verts.len() as u32;
            verts.extend_from_slice(&[Vertex::default(); 4]);
            self.group_quads.insert(id, start);
        }
        for bake in self.static_render.bakes.values_mut() {
            let start = verts.len() as u32;
            verts.extend_from_slice(
                &self.list.vertices[bake.vstart as usize..bake.vstart as usize + 4],
            );
            bake.vstart = start;
        }
        self.list.vertices = verts;
        self.vertex_holes = 0;
        self.list.dirty.all = true;
    }

    fn lower_item(
        &mut self,
        it: &Item,
        tables: &TableView<'_>,
    ) -> (Lowered, TexSizes, Vec<(Id, i64)>) {
        let t = prof::start();
        let spare = std::mem::take(&mut self.spare);
        let selected = self.flipbooks.as_ref().and_then(|books| books.selected(it));
        let mut lowered = match selected {
            Some((command, frame))
                if flipbook::frame_resident(tables.state, &self.resident, frame.texture) =>
            {
                lower::lower_flipbook(
                    &it.commands,
                    tables,
                    self.sabotage.lower,
                    spare.lowered,
                    command,
                    frame,
                )
            }
            _ => lower::lower_reusing(&it.commands, tables, self.sabotage.lower, spare.lowered),
        };
        // The selected page is a dependency even when the original command is the fallback.
        if let Some((_, frame)) = selected {
            if !lowered.texture_deps.contains(&frame.texture) {
                lowered.texture_deps.push(frame.texture);
            }
        }
        // Availability and UV scale depend on a canvas texture's diffuse and a proxy's target.
        // Keep those dependencies before payloads exist, following a diffuse proxy one hop just
        // as TableView::drawable does, so image arrivals re-lower the named items.
        if !self.sabotage.canvas_texture_deps_dropped {
            for i in 0..lowered.texture_deps.len() {
                let Some(texture) = tables
                    .state
                    .textures
                    .get(&lowered.texture_deps[i])
                    .filter(|t| t.status == EntryStatus::Ok)
                else {
                    continue;
                };
                let Some(sampled) = (match texture.kind {
                    TextureKind::Canvas => texture.canvas.as_ref().and_then(|c| c.diffuse),
                    TextureKind::Proxy => Some(texture.id),
                    _ => None,
                }) else {
                    continue;
                };
                if !lowered.texture_deps.contains(&sampled) {
                    lowered.texture_deps.push(sampled);
                }
                if let Some(target) = tables
                    .state
                    .textures
                    .get(&sampled)
                    .filter(|t| t.kind == TextureKind::Proxy && t.status == EntryStatus::Ok)
                    .and_then(|t| t.target)
                    .and_then(|id| tables.state.textures.get(&id))
                    .filter(|t| !matches!(t.kind, TextureKind::Proxy | TextureKind::Canvas))
                    .map(|t| t.id)
                {
                    if !lowered.texture_deps.contains(&target) {
                        lowered.texture_deps.push(target);
                    }
                }
            }
        }
        prof::add(prof::LOWER, t);
        for (s, n) in &lowered.shortcuts {
            *self.shortcut_totals.entry(s.as_str()).or_insert(0) += u64::from(*n);
        }
        self.multimesh_commands += u64::from(lowered.multimesh_drawn);
        self.particles_commands += u64::from(lowered.particles_drawn);
        let mut tex_sizes = spare.tex_sizes;
        tex_sizes.clear();
        tex_sizes.extend(
            lowered
                .texture_deps
                .iter()
                .map(|id| (*id, lower::Tables::texture_size(tables, *id))),
        );
        let mut mesh_versions = spare.mesh_versions;
        mesh_versions.clear();
        mesh_versions.extend(lowered.mesh_deps.iter().map(|id| {
            (
                *id,
                tables.state.meshes.get(id).map(|m| m.version).unwrap_or(-1),
            )
        }));
        (lowered, tex_sizes, mesh_versions)
    }

    /// G7o3: install a re-lowering in `rec`, keeping the replaced buffers as the next spare.
    fn install_lowering(
        spare: &mut Spare,
        rec: &mut ItemRec,
        lowered: Lowered,
        tex_sizes: TexSizes,
        mesh_versions: Vec<(Id, i64)>,
    ) {
        spare.lowered = std::mem::replace(&mut rec.lowered, lowered);
        spare.tex_sizes = std::mem::replace(&mut rec.tex_sizes, tex_sizes);
        spare.mesh_versions = std::mem::replace(&mut rec.mesh_versions, mesh_versions);
    }

    /// GRH: a fresh applier that replaces `old` after a transport skip (a live coding resync)
    /// inherits what the GPU still holds: the resident textures and the kept payloads. Its first
    /// apply is then the native receiver's reconcile: a texture whose chosen payload is the one
    /// already resident is not uploaded again, and what left the table is freed. Without it the
    /// full transaction re-queues every texture's pixels into the draw list's byte arena at once
    /// (+384 MB of wasm heap on STS2 combat) to put back what the GPU holds.
    ///
    /// Pending texture operations travel with that residency: an upload may not have reached
    /// the executor yet. Call before the fresh applier queues any operations of its own.
    pub fn inherit_residency(&mut self, mut old: Applier) {
        self.inherit_pending_texture_ops(&mut old);
        self.list.texture_sizes = old.list.texture_sizes;
        self.resident = old.resident;
        self.uploaded_hashes = old.uploaded_hashes;
        self.kept = old.kept;
        self.preview_applied_revision = old.preview_applied_revision;
        self.preview_gpu = old.preview_gpu;
        // The session's delivery choices (and the payloads it refused) are the viewer's, not the
        // applier's: a default `delivery` would pick other variants than the ones resident.
        self.delivery = old.delivery;
        self.stream_version = old.stream_version;
        self.map_opacity_active = old.map_opacity_active;
    }

    /// Carry GPU residency and advisory previews into a fresh live session. The first
    /// transaction reconciles them with the new names, which the session header cannot supply.
    pub fn inherit_session_residency(&mut self, mut old: Self) {
        self.carry_loading_previews(&mut old);
        old.retire_session_aliases();
        let stream_version = self.stream_version;
        let mut delivery = std::mem::take(&mut self.delivery);
        delivery.refused.append(&mut old.delivery.refused);
        self.inherit_residency(old);
        self.delivery = delivery;
        self.stream_version = stream_version;
    }

    /// Surface targets belong to the old session and their texture aliases must be recreated.
    fn retire_session_aliases(&mut self) {
        for id in self.surface_aliases.keys().copied().chain(
            self.static_render.bakes.values().map(|bake| bake.texture),
        ) {
            self.resident.remove(&id);
            self.list.free_texture(id);
        }
    }

    /// Ids whose GPU textures or aliases need retirement when residency is discarded. Pending
    /// frees can still name executor textures that already left the applier's size table.
    pub fn into_session_texture_ids(mut self) -> impl Iterator<Item = Id> {
        self.retire_session_aliases();
        self.list.texture_sizes.into_keys().chain(
            self.list.texture_ops.into_iter().map(|op| op.id()),
        )
    }

    /// Carry an old applier's unconsumed texture operations into a fresh applier, even when
    /// residency is deliberately rebuilt. The executor still owns textures named by queued
    /// frees and logical size changes. Move both payload stores with the queue so arena offsets
    /// and shared indices keep addressing the same bytes, ahead of any newly queued operations.
    /// Surface passes clear their duplicate texture queues after applying; only the root's
    /// queue reaches the executor.
    ///
    /// # Panics
    /// If this applier has already queued texture operations or their bytes.
    pub fn inherit_pending_texture_ops(&mut self, old: &mut Applier) {
        assert!(
            self.list.texture_ops.is_empty()
                && self.list.texture_bytes.is_empty()
                && self.list.texture_shared.is_empty(),
            "inherit pending texture operations before queuing new ones"
        );
        self.list.texture_ops = std::mem::take(&mut old.list.texture_ops);
        self.list.texture_bytes = std::mem::take(&mut old.list.texture_bytes);
        self.list.texture_shared = std::mem::take(&mut old.list.texture_shared);
    }

    /// Step 2's half of the applier (Q14c): update the named textures from the accepted
    /// transaction and choose which textures this transaction looks at. Must run once between
    /// `accept` and `apply` (`apply` runs it itself when the adapter did not).
    pub fn prepare(&mut self, state: &ResolvedState, delta: &TxDelta) {
        let t = prof::start();
        self.names.diffuse_proxies = self.loading_placeholder == LoadingPlaceholder::Preview;
        self.names.update(state, delta, self.first);
        let candidates = residency::candidates(
            &mut self.names,
            state,
            delta,
            self.first,
            self.sabotage.reupload,
        );
        if self.prepared {
            // G7q: a second transaction before the apply: fold it in.
            let mut merged = self
                .merged
                .take()
                .or_else(|| self.last_delta.take())
                .unwrap_or_default();
            merged.merge(delta);
            self.merged = Some(merged);
            self.pending.extend(candidates);
        } else {
            self.pending = candidates;
            self.last_delta = Some(delta.clone());
        }
        self.prepared = true;
        prof::add(prof::PREPARE, t);
    }

    /// Whether texture `id` is named: drawn by a command of the accepted state, or named by a
    /// material or canvas texture (an entry only listed in the texture table is not).
    pub fn texture_named(&self, id: Id) -> bool {
        self.names.is_named(id)
    }

    /// The texture ids the prepared transaction(s) look at: those that became named (drawn by a
    /// command, or named by a material or canvas texture) and the named entries they upserted.
    /// Call after [`Applier::prepare`]; empty once `apply` ran.
    pub fn prepared_textures(&self) -> impl Iterator<Item = Id> + '_ {
        self.pending.iter().copied()
    }

    fn texture_upload_hash(&self, state: &ResolvedState, id: &Id) -> Option<Hash> {
        let t = state.textures.get(id)?;
        let sel = self.delivery.select(t)?;
        let resident = self.resident.get(id);
        let same = resident.is_some_and(|r| r.hash == Some(sel.hash));
        // Under keep, a payload of this entry's version can stay resident.
        let kept = !same && resident.is_some_and(|r| kept_hash(&self.delivery, r, t).is_some());
        (!kept && (!same || self.sabotage.reupload)).then_some(sel.hash)
    }

    /// Selected hashes that the prepared transaction would upload if their pixels are available,
    /// including textures named by its flip-book frames.
    pub fn prepared_texture_uploads<'a>(
        &'a self,
        state: &'a ResolvedState,
    ) -> impl Iterator<Item = Hash> + 'a {
        let flipbook_textures = self
            .flipbooks
            .as_ref()
            .filter(|books| self.prepared && books.textures_dirty)
            .into_iter()
            .flat_map(|books| &books.textures);
        self.prepared
            .then_some(&self.pending)
            .into_iter()
            .flatten()
            .chain(flipbook_textures)
            .filter_map(move |id| self.texture_upload_hash(state, id))
    }

    /// The payload hashes this transaction needs that `store` does not hold, in the native
    /// receiver's order (shaders of named materials, meshes, then named textures by id): Q14c's
    /// needed set. Call after [`Applier::prepare`].
    pub fn needed(
        &self,
        state: &ResolvedState,
        delta: &TxDelta,
        store: &PayloadStore,
        out: &mut Vec<crate::state::Hash>,
    ) {
        // G7q: every transaction prepared since the last apply (one: the caller's delta).
        let delta = self.merged.as_ref().unwrap_or(delta);
        out.clear();
        let push = |h: crate::state::Hash, out: &mut Vec<crate::state::Hash>| {
            if !store.has(&h) && !out.contains(&h) {
                out.push(h);
            }
        };
        for sid in self.names.shaders(state).iter() {
            if let Some(h) = state.shaders.get(sid)
                .filter(|s| s.source == Some(ShaderSource::Payload))
                .and_then(|s| s.hash) {
                push(h, out);
            }
        }
        // PSE (render-stream-12.md "As built (PSE)"): a process material that sets a switch uniform
        // keys from its shader's declarations, so that shader's code is fetched too.
        if !state.particles.is_empty() {
            for h in particles::switch_candidate_shader_hashes(state) {
                push(h, out);
            }
        }
        let meshes: Vec<Id> = if self.first {
            state.meshes.keys().copied().collect()
        } else {
            delta.meshes_upserted.clone()
        };
        for id in meshes {
            if let Some(m) = state.meshes.get(&id) {
                if m.status == EntryStatus::Ok {
                    // /11: a dynamic surface has no payload to fetch.
                    for h in m.surfaces.iter().filter_map(|s| s.hash) {
                        push(h, out);
                    }
                }
            }
        }
        for hash in self.pending.iter().filter_map(|id| self.texture_upload_hash(state, id)) {
            if !store.has_pixels(&hash) && !out.contains(&hash) {
                out.push(hash);
            }
        }
        if store.opacity_maps_enabled() {
            for id in self.pending.iter().chain(self.resident.keys()) {
                let Some(t) = state.textures.get(id) else { continue; };
                let hash = self.resident.get(id).and_then(|r| kept_hash(&self.delivery, r, t))
                    .or_else(|| self.delivery.select(t).map(|s| s.hash));
                if let Some(v) = t.variants.iter().find(|v| {
                    Some(v.hash) == hash && store.may_use_opacity_map(v, self.delivery.has_family("astc"))
                }) {
                    if let Some((map, _)) = v.opacity { push(map, out); }
                }
            }
        }
    }

    /// A live client stops waiting for `hash`, which is still being fetched: the transaction
    /// applies without it. A texture or mesh entry selecting it stays not resident meanwhile,
    /// except that a UASTC upgrade can keep a texture's resident payload of the same version.
    /// Deferred shader code (pending, or unavailable) is a distinct state
    /// from a refused program: a material whose shader has no program and deferred code draws
    /// nothing of its own, never shaderless or as its builtin (`material_unswapped`), until the
    /// code arrives and compiles ([`Applier::pending_shaders_held`]).
    pub fn defer(&mut self, hash: Hash) {
        self.deferred.insert(hash);
        if let Some(books) = &mut self.flipbooks {
            books.deferred.remove(&hash);
        }
    }

    /// The payload is only named by flip-book frames. A later ordinary need may promote it.
    pub fn defer_flipbook(&mut self, hash: Hash) {
        if self.deferred.insert(hash) {
            self.flipbooks.get_or_insert_with(Default::default).deferred.insert(hash);
        }
    }

    /// Refuse a failed transcode and defer its replacements in the current texture state, even
    /// when the transaction that requested it has already applied. Return the replacement hashes
    /// of named textures that still need an upload so the caller can fetch missing bodies.
    pub fn refuse_transcode(&mut self, state: &ResolvedState, hash: Hash) -> Vec<Hash> {
        self.refuse_variants(state, &[hash])
    }

    /// Drop compressed uploads the context cannot take. Only the latest upload for each
    /// texture represents its residency: an earlier folded upload can have been superseded.
    /// Every compressed variant for an affected image has the same dimensions.
    pub fn refuse_oversized_uploads(
        &mut self,
        state: &ResolvedState,
        store: &PayloadStore,
        max_side: u32,
    ) -> (Vec<Hash>, Vec<Hash>) {
        let oversized = |width, height| width > max_side || height > max_side;
        let mut failed = Vec::new();
        self.list.texture_ops.retain(|op| {
            let gsw_canvas_draw_list::TextureOp::UploadCompressed { id, width, height, .. } = *op else {
                return true;
            };
            if !oversized(width, height) {
                return true;
            }
            if let Some(hash) = self.resident.get(&id).and_then(|r| r.hash).filter(|hash| {
                store.textures.get(hash).is_some_and(|px| {
                    px.compressed.is_some() && oversized(px.width, px.height)
                })
            }) {
                failed.push(hash);
            }
            false
        });
        failed.sort_unstable();
        failed.dedup();

        let mut refused = failed.clone();
        let max = i64::from(max_side);
        for t in state.textures.values() {
            if (t.width > max || t.height > max)
                && t.variants.iter().any(|v| failed.contains(&v.hash))
            {
                refused.extend(t.variants.iter().map(|v| v.hash));
            }
        }
        refused.sort_unstable();
        refused.dedup();

        for hash in failed {
            self.restore_unavailable(hash);
        }
        let replacements = self.refuse_variants(state, &refused);
        (refused, replacements)
    }

    fn refuse_variants(&mut self, state: &ResolvedState, hashes: &[Hash]) -> Vec<Hash> {
        if hashes.is_empty() {
            return Vec::new();
        }
        let affected: Vec<_> = state
            .textures
            .values()
            .filter(|t| {
                self.texture_named(t.id)
                    && self.delivery.select(t).is_some_and(|sel| {
                        sel.encoding != "decoded" && hashes.contains(&sel.hash)
                    })
            })
            .collect();
        for &hash in hashes {
            self.deferred.remove(&hash);
            self.delivery.refuse(hash);
        }

        let mut replacements = Vec::new();
        for t in affected {
            let Some(sel) = self.delivery.select(t) else {
                continue;
            };
            if self
                .resident
                .get(&t.id)
                .is_some_and(|r| r.hash == Some(sel.hash))
            {
                self.kept.remove(&t.id);
                continue;
            }
            self.deferred.insert(sel.hash);
            replacements.push(sel.hash);
        }
        replacements.sort_unstable_by_key(|h| h.0);
        replacements.dedup();
        replacements
    }

    /// Drops every deferred hash `named` rejects (the newest accepted state names it no longer):
    /// nothing waits for it, so it never holds the set (a live client calls this after each
    /// accepted transaction, only while the set is not empty).
    pub fn prune_deferred(&mut self, named: impl Fn(&Hash) -> bool) -> usize {
        let before = self.deferred.len();
        self.deferred.retain(|h| named(h));
        if let Some(books) = &mut self.flipbooks {
            books.deferred.retain(|h| self.deferred.contains(h));
        }
        before - self.deferred.len()
    }

    /// The deferred hashes (diagnostics and tests).
    pub fn deferred_hashes(&self) -> impl Iterator<Item = &Hash> {
        self.deferred.iter()
    }

    /// A context restore found `hash` (a resident texture payload the store no longer holds)
    /// unavailable: it is deferred, and every texture resident from it leaves residency (its GPU
    /// object freed, never drawn from stale contents) and is re-lowered by the next apply, a
    /// [`Applier::revisit`] when no transaction is prepared, else that transaction's own apply.
    /// Returns how many textures left residency.
    pub fn restore_unavailable(&mut self, hash: Hash) -> usize {
        self.defer(hash);
        let ids: Vec<Id> = self
            .resident
            .iter()
            .filter(|(_, r)| r.hash == Some(hash))
            .map(|(id, _)| *id)
            .collect();
        for &id in &ids {
            if let Some(r) = self.resident.remove(&id) {
                if matches!(r.kind, TextureKind::Image | TextureKind::Placeholder) {
                    self.list.free_texture(id);
                    self.stats.texture_frees += 1;
                }
                self.account.freed += 1;
            }
            self.kept.remove(&id);
            self.restore_resized.push(id);
        }
        if !ids.is_empty() {
            self.surfaces_rebuild = true;
        }
        // A cover drawing from a freed texture draws nothing until the next apply: what it hid
        // must be in the list meanwhile.
        if !ids.is_empty() && self.request_cover(false) {
            self.expected_calls = Some(self.list.merged_draw_count() as u32);
        }
        ids.len()
    }

    pub fn is_deferred(&self, hash: &Hash) -> bool {
        self.deferred.contains(hash)
    }

    /// The payloads deferred and not yet in the store.
    pub fn deferred_len(&self) -> usize {
        self.deferred.len()
    }

    /// The deferred payloads that reached `store` stop being deferred, and the texture entries
    /// selecting one re-sync at the next apply (a mesh needs nothing: every named mesh is
    /// compared with the store at each apply). True when one arrived. Between `prepare` and
    /// `apply`.
    pub fn absorb_deferred(&mut self, state: &ResolvedState, store: &PayloadStore) -> bool {
        if self.deferred.is_empty() {
            return false;
        }
        let arrived: Vec<Hash> = self
            .deferred
            .iter()
            .filter(|h| store.has_body(h))
            .copied()
            .collect();
        if arrived.is_empty() {
            return false;
        }
        for h in &arrived {
            self.deferred.remove(h);
        }
        if let Some(books) = &mut self.flipbooks {
            let selected: Vec<_> = books
                .selected_payloads(state, &self.delivery)
                .filter_map(|(id, h)| arrived.contains(&h).then_some(id))
                .collect();
            books.dirty.extend(selected);
            for hash in &arrived {
                books.deferred.remove(hash);
            }
        }
        self.surfaces_rebuild = true;
        for (id, t) in &state.textures {
            if self
                .delivery
                .select(t)
                .is_some_and(|sel| arrived.contains(&sel.hash))
            {
                self.pending.insert(*id);
            }
        }
        true
    }

    /// Whether a conditional revisit has pending resource or program work.
    pub fn needs_revisit(&self, state: &ResolvedState, store: &PayloadStore) -> bool {
        (self.loading_placeholder == LoadingPlaceholder::Preview
            && self.preview_applied_revision != self.loading_preview_revision)
            || !self.restore_resized.is_empty()
            || self.programs_dirty
            || match self.flipbooks.as_ref().filter(|b| !b.deferred.is_empty()) {
                None => self.deferred.iter().any(|h| store.has_body(h)),
                Some(books) => {
                    self.deferred
                        .iter()
                        .any(|h| !books.deferred.contains(h) && store.has_body(h))
                        || books.selected_payloads(state, &self.delivery).any(|(_, h)| {
                            books.deferred.contains(&h) && store.has_body(&h)
                        })
                }
            }
    }

    /// With no transaction waiting: make arrived payloads resident and re-lower their users
    /// through an empty delta. Off-screen flip-book frames can stay in the store until the next
    /// apply. Also revisits unavailable textures and newly linked programs.
    pub fn revisit(&mut self, state: &ResolvedState, store: &PayloadStore) -> bool {
        self.needs_revisit(state, store) && self.reapply(state, store)
    }

    /// With no transaction waiting: an apply of an empty delta over the same state, whatever
    /// changed outside a transaction (a [`Applier::revisit`]'s reasons, or emitter buffers a client
    /// set after its simulation settled). False (nothing applied) while a transaction is prepared.
    pub fn reapply(&mut self, state: &ResolvedState, store: &PayloadStore) -> bool {
        if self.prepared {
            return false;
        }
        let empty = TxDelta {
            seq: state.seq,
            ..TxDelta::default()
        };
        self.prepare(state, &empty);
        self.absorb_deferred(state, store);
        self.apply(state, &empty, store);
        true
    }

    /// Bring residency in line with the texture table, the native receiver's way (`residency`):
    /// free what left the table or became a tombstone, then create, update or replace each chosen
    /// named texture. Returns the ids whose drawable size changed.
    fn sync_textures(
        &mut self,
        state: &ResolvedState,
        delta: &TxDelta,
        payloads: &PayloadStore,
        keep: &IntegerIdSet,
    ) -> Vec<Id> {
        use residency::{Resident, Upload};
        let mut resized = Vec::new();
        // Frees first, ascending (`rs_applier.gd` walks the resident ids sorted).
        let mut gone: Vec<Id> = if self.first {
            self.resident.keys().copied().collect()
        } else {
            delta
                .textures_removed
                .iter()
                .chain(delta.textures_upserted.iter())
                .copied()
                .collect()
        };
        gone.sort_unstable();
        gone.dedup();
        for id in gone {
            // FRZ-HOOK: a held record still draws from this texture; keep it resident so the
            // retention sweep keeps its payload.
            if keep.contains(&id) {
                continue;
            }
            let is_gone = state.textures.get(&id).is_none_or(|t| {
                t.status == EntryStatus::Freed
                    || (self.first
                        && (t.status != EntryStatus::Ok || self.resident[&id].kind != t.kind))
            });
            if !is_gone {
                continue;
            }
            self.kept.remove(&id);
            if let Some(r) = self.resident.remove(&id) {
                if bindable(r.kind) {
                    self.list.free_texture(id);
                    self.stats.texture_frees += 1;
                }
                self.surface_aliases.remove(&id);
                self.account.freed += 1;
                resized.push(id);
            }
        }
        if let Some(books) = &mut self.flipbooks {
            if std::mem::take(&mut books.textures_dirty) {
                self.pending.extend(&books.textures);
            }
        }
        let pending = std::mem::take(&mut self.pending);
        for &id in &pending {
            let Some(t) = state.textures.get(&id) else {
                continue;
            };
            if t.status != EntryStatus::Ok {
                continue;
            }
            match t.kind {
                TextureKind::Placeholder => {
                    if self
                        .resident
                        .get(&id)
                        .is_some_and(|r| r.kind == TextureKind::Placeholder)
                    {
                        continue;
                    }
                    let placeholder = Resident {
                        kind: TextureKind::Placeholder,
                        hash: None,
                        format: String::new(),
                        width: 0,
                        height: 0,
                        mipmaps: false,
                        uastc: false,
                        version: t.version,
                        opacity: None,
                    };
                    match self.resident.insert(id, placeholder) {
                        Some(_) => self.account.replaced += 1,
                        None => self.account.created += 1,
                    }
                    self.list
                        .upload_texture(id, 4, 4, &residency::placeholder_checker());
                    self.stats.texture_uploads += 1;
                    self.stats.texture_upload_bytes += 64;
                    resized.push(id);
                    self.account.uploads.push(Upload {
                        id,
                        hash: None,
                        op: "placeholder",
                        data_bytes: 0,
                        encoding: None,
                    });
                }
                // render-stream/16: a viewport's render target is an alias of its surface's
                // colour texture (TextureOp::Surface), defined once; it holds no bytes. A proxy
                // never becomes resident: draws bind its target (`proxy_hop`).
                TextureKind::Viewport => {
                    let Some(vp) = t.viewport else {
                        continue;
                    };
                    if self
                        .resident
                        .get(&id)
                        .is_some_and(|r| r.kind == TextureKind::Viewport)
                    {
                        continue;
                    }
                    self.resident.insert(
                        id,
                        Resident {
                            kind: TextureKind::Viewport,
                            hash: None,
                            format: String::new(),
                            width: 0,
                            height: 0,
                            mipmaps: false,
                            uastc: false,
                            version: t.version,
                            opacity: None,
                        },
                    );
                    self.surface_aliases.insert(id, vp);
                    self.list.alias_surface(id, vp as u32);
                    self.account.created += 1;
                    resized.push(id);
                }
                TextureKind::Proxy => {}
                TextureKind::Canvas => {
                    if self.resident.contains_key(&id) {
                        continue;
                    }
                    self.resident.insert(
                        id,
                        Resident {
                            kind: TextureKind::Canvas,
                            hash: None,
                            format: String::new(),
                            width: 0,
                            height: 0,
                            mipmaps: false,
                            uastc: false,
                            version: t.version,
                            opacity: None,
                        },
                    );
                    self.account.created += 1;
                    self.account.uploads.push(Upload {
                        id,
                        hash: None,
                        op: "canvas",
                        data_bytes: 0,
                        encoding: None,
                    });
                }
                TextureKind::Image => {
                    // G8kp: D3's choice of payload (the base `decoded` hash by default).
                    let Some(sel) = self.delivery.select(t) else {
                        continue;
                    };
                    let hash = sel.hash;
                    let encoding = (self.stream_version >= 9).then_some(sel.encoding);
                    let old = self.resident.get(&id).cloned();
                    let same = old
                        .as_ref()
                        .is_some_and(|r| r.kind == TextureKind::Image && r.hash == Some(hash));
                    // D6 (G8ku; G8kb in GSW): `keep` holds any payload of the entry's current
                    // version, so a variant appearing at an equal version is not refetched;
                    // `upgrade` switches to it. The kept hash is what the texture draws from.
                    let kept = !same && old.as_ref().and_then(|r| kept_hash(&self.delivery, r, t)).is_some();
                    if (same || kept) && !self.sabotage.reupload {
                        if let Some(r) = self.resident.get_mut(&id) {
                            r.version = t.version;
                            if kept {
                                self.kept.insert(id, r.hash.unwrap_or(hash));
                            } else {
                                self.kept.remove(&id);
                            }
                        }
                        continue;
                    }
                    if self.sabotage.stale_texture
                        && old
                            .as_ref()
                            .is_some_and(|r| r.kind == TextureKind::Image && r.format == "RGBA8")
                    {
                        continue;
                    }
                    let Some(px) = payloads.textures.get(&hash).filter(|_| payloads.has_pixels(&hash)) else {
                        if self.deferred.contains(&hash) {
                            // An upgraded encoding can arrive after the current content was drawn.
                            if sel.encoding == "uastc" {
                                let current = old
                                    .as_ref()
                                    .filter(|r| {
                                        r.kind == TextureKind::Image && r.version == t.version
                                    })
                                    .and_then(|r| r.hash)
                                    .filter(|h| {
                                        t.hash == Some(*h) || t.variants.iter().any(|v| v.hash == *h)
                                    });
                                if let Some(h) = current {
                                    self.kept.insert(id, h);
                                    continue;
                                }
                            }
                            let gpu = old.as_ref().is_some_and(|r| {
                                matches!(r.kind, TextureKind::Image | TextureKind::Placeholder)
                            });
                            if gpu {
                                self.resident.remove(&id);
                                self.kept.remove(&id);
                                self.list.free_texture(id);
                                self.stats.texture_frees += 1;
                                self.account.freed += 1;
                                resized.push(id);
                            }
                        }
                        continue;
                    };
                    let op = match &old {
                        None => {
                            self.account.created += 1;
                            "create"
                        }
                        Some(r)
                            if r.kind == TextureKind::Image
                                && r.format == px.format
                                && r.width == px.width
                                && r.height == px.height
                                && r.mipmaps == px.mipmaps =>
                        {
                            self.account.updated += 1;
                            "update"
                        }
                        Some(_) => {
                            self.account.replaced += 1;
                            "replace"
                        }
                    };
                    if old.as_ref().map(|o| (o.kind, o.width, o.height))
                        != Some((TextureKind::Image, px.width, px.height))
                    {
                        resized.push(id);
                    }
                    self.resident.insert(
                        id,
                        Resident {
                            kind: TextureKind::Image,
                            hash: Some(hash),
                            format: px.format.clone(),
                            width: px.width,
                            height: px.height,
                            mipmaps: px.mipmaps,
                            uastc: sel.encoding == "uastc",
                            version: t.version,
                            opacity: px.opacity.clone(),
                        },
                    );
                    self.kept.remove(&id);
                    debug_assert!(payloads.has_pixels(&hash));
                    self.uploaded_hashes.insert(hash);
                    upload_pixels(&mut self.list, id, px, self.sabotage.arena_upload);
                    self.stats.texture_uploads += 1;
                    self.stats.texture_upload_bytes += px.held_bytes();
                    self.account.upload_bytes += px.data_len as u64;
                    self.account.uploads.push(Upload {
                        id,
                        hash: Some(hash),
                        op,
                        data_bytes: px.data_len as u64,
                        encoding,
                    });
                }
            }
        }
        self.pending = pending;
        // A map may arrive or change while the block payload stays resident. Refresh facts without
        // uploading pixels; disabling maps clears previously attached proofs on the next apply.
        if payloads.opacity_maps_enabled() || self.map_opacity_active {
            let mut changed = false;
            for r in self.resident.values_mut() {
                if crate::delivery::block_family(&r.format).is_some() {
                    let next = r.hash.and_then(|h| payloads.textures.get(&h))
                        .and_then(|px| px.opacity.clone());
                    changed |= r.opacity.as_ref().map(|o| o.id())
                        != next.as_ref().map(|o| o.id());
                    r.opacity = next;
                }
            }
            if changed { self.opacity_changed(); }
        }
        // Logical size can change while a resident payload stays identical (size_override).
        // Apply it after uploads, whose helpers seed the payload's source dimensions.
        // Viewport aliases read the live surface target: it can resize without a texture upsert.
        for &id in &self.pending {
            if let Some(t) = state.textures.get(&id) {
                let size = match t.kind {
                    TextureKind::Image if t.status == EntryStatus::Ok => {
                        Some(t.logical_size().map(|n| n.max(1) as u32))
                    }
                    _ => None,
                };
                if let Some(size) = size {
                    self.list.set_texture_size(id, size[0], size[1]);
                }
            }
        }
        self.map_opacity_active = payloads.opacity_maps_enabled();
        resized
    }

    /// Apply the last accepted transaction (`state`, `delta`) to the packed list. `payloads` must
    /// hold every hash the state needs (the adapter blocks `apply` until `needed` is empty).
    pub fn apply(
        &mut self,
        state: &ResolvedState,
        delta: &TxDelta,
        payloads: &PayloadStore,
    ) -> &ApplyStats {
        self.stats = ApplyStats::default();
        self.account = Default::default();
        self.serial += 1;
        let static_active = !self.static_cache.is_empty();
        if static_active {
            if !self.static_render.reentry {
                self.static_cache.begin_frame();
            }
        }
        self.shader_refusals.clear();
        self.bindings_changed.clear();
        if !self.prepared {
            self.prepare(state, delta);
        }
        self.prepared = false;
        self.last_delta = None;
        // P3-TM: TIME for every program that reads it (the executor sets it per frame).
        if self.policy.shader_time == ShaderTime::Pinned && self.pinned_shader_time.is_none() {
            self.pinned_shader_time = state.shader_time.map(|t| t as f32);
        }
        self.list.shader_time = time::shader_time_policy(
            state.shader_time,
            self.policy.shader_time,
            self.pinned_shader_time.map(f64::from),
            self.sabotage.shader_time_frozen,
        ) as f32;
        // G7q: every transaction prepared since the last apply, merged (one: the caller's).
        let merged = self.merged.take();
        let delta = merged.as_ref().unwrap_or(delta);
        if static_active {
            self.absorb_deferred(state, payloads);
            self.begin_static(state, delta, payloads);
        }
        // Frozen subtree: one membership sync per apply. `frozen` (the held items) is
        // tested once below; only when it is non-empty do the upsert/removal paths look it up.
        self.sync_frozen(state);
        // A fresh applier (a coding resync's rebuild) holds no records: a member the state no
        // longer holds was a held record lost with the old applier, so it leaves the membership.
        if self.first && !self.frozen.is_empty() {
            self.frozen.retain(|id, _| state.items.contains_key(id));
            self.frozen_res_dirty = true;
        }
        let frozen = !self.frozen.is_empty();
        let hold_frozen = frozen && !self.ov_sabotage.frozen_still_applies;
        let reconcile = std::mem::take(&mut self.reconcile_frozen);
        self.static_render.released = false;
        // Mesh residency first (the lowering draws the resident surfaces): the native receiver
        // applies meshes before it replays commands (`rs_applier.gd` step 3b).
        let t = prof::start();
        let mut mesh_res = std::mem::take(&mut self.meshes);
        mesh_res.sabotage = self.sabotage.mesh;
        // G7o3: a fresh applier lists every id once; a patch borrows the delta's lists. FRZ-HOOK:
        // an unfreeze re-reads every item from the state.
        let all_items: Vec<Id> = if self.first || reconcile {
            state.items.keys().copied().collect()
        } else {
            Vec::new()
        };
        // render-stream/16: a surface applier's items are its rows' reach (surfaces.rs).
        let (surface_ups, surface_rems) = if self.surface.is_some() {
            self.surface_membership(state, delta)
        } else {
            (Vec::new(), Vec::new())
        };
        let mut upserted: &[Id] = if self.surface.is_some() {
            &surface_ups
        } else if self.first || reconcile {
            &all_items
        } else {
            &delta.items_upserted
        };
        // FRZ-HOOK: the removed ids actually dropped. Held items stay (their records are kept);
        // the upsert filter runs after `renamed`, since a rename can re-list upserted items.
        let removed_vec: Vec<Id>;
        let removed: &[Id] = if self.surface.is_some() {
            &surface_rems
        } else if hold_frozen {
            removed_vec = delta
                .items_removed
                .iter()
                .copied()
                .filter(|id| !self.frozen.contains_key(id))
                .collect();
            &removed_vec
        } else {
            &delta.items_removed
        };
        // PM3: a multimesh whose mesh moved re-names the mesh residency of the items drawing it.
        let mut remeshed: Vec<Id> = Vec::new();
        for id in &delta.multimeshes_removed {
            self.mm_mesh.remove(id);
        }
        let mm_ids: Vec<Id> = if self.first {
            state.multimeshes.keys().copied().collect()
        } else {
            delta.multimeshes_upserted.clone()
        };
        for id in mm_ids {
            let mesh = state.multimeshes.get(&id).and_then(|m| m.mesh);
            if self.mm_mesh.insert(id, mesh) != Some(mesh) {
                remeshed.push(id);
            }
        }
        // PM6b: likewise an emitter whose draw pass mesh moved.
        let mut pt_remeshed: Vec<Id> = Vec::new();
        for id in &delta.particles_removed {
            self.pt_mesh.remove(id);
        }
        let pt_ids: Vec<Id> = if self.first {
            state.particles.keys().copied().collect()
        } else {
            delta.particles_upserted.clone()
        };
        for id in pt_ids {
            let mesh = particles_mesh(state, id);
            if self.pt_mesh.insert(id, mesh) != Some(mesh) {
                pt_remeshed.push(id);
            }
        }
        let renamed: Vec<Id>;
        if !self.first && (!remeshed.is_empty() || !pt_remeshed.is_empty()) {
            renamed = state
                .items
                .iter()
                .filter(|(id, it)| {
                    !upserted.contains(id)
                        && self.is_member(**id)
                        && it.commands.list.iter().any(|c| {
                            matches!(c, crate::state::Command::Multimesh { multimesh, .. }
                                if remeshed.contains(multimesh))
                                || matches!(c, crate::state::Command::Particles { particles, .. }
                                    if pt_remeshed.contains(particles))
                        })
                })
                .map(|(id, _)| *id)
                .chain(upserted.iter().copied())
                .collect();
            upserted = &renamed;
        }
        // FRZ-HOOK: filter the held items out of the classify/mesh lists. A new item under a held
        // ancestor (anywhere up its parent chain) is held from its first frame. A fresh applier's
        // first apply (a coding resync's rebuild) has no held records: it draws the members from
        // the state, so the frozen subtree shows the host's state at the resync, and holds them
        // from the next transaction on. `frozen-still-applies` accepts both upserts and removals
        // so the frozen subtree paints the host changes.
        let up_vec: Vec<Id>;
        if hold_frozen {
            let first = self.first;
            let mut free = std::collections::HashSet::new();
            up_vec = upserted
                .iter()
                .copied()
                .filter(|&id| self.held_root(state, id, &mut free).is_none() || first)
                .collect();
            upserted = &up_vec;
        }
        // FRZ-HOOK: keep the held records' textures and meshes resident, so the retention sweep
        // keeps their payloads (`frozen-sweeps` drops them instead: see referenced_payload_hashes).
        // Cached across applies; taken out of `self` while the residency syncs borrow it.
        self.frozen_resources();
        let frozen_res = std::mem::take(&mut self.frozen_res);
        let (frozen_tex, frozen_mesh) = (&frozen_res.0, &frozen_res.1);
        mesh_res.sync(
            state,
            upserted,
            removed,
            self.first,
            frozen_mesh,
            payloads,
            &self.deferred,
        );
        prof::add(prof::MESH_SYNC, t);
        let t = prof::start();
        let mut why = if self.first { Why::FIRST } else { 0 };
        if delta.defaults_changed {
            why |= Why::DEFAULTS;
        }
        // Materials, shaders and canvas textures decide blends and samplers: a real change re-walks.
        for id in &delta.materials_removed {
            if self.materials.remove(id).is_some() {
                why |= Why::MATERIAL;
            }
        }
        for id in &delta.shaders_removed {
            if self.shaders.remove(id).is_some() {
                why |= Why::MATERIAL;
            }
        }
        for id in &delta.textures_removed {
            if self.canvas_textures.remove(id).is_some() {
                why |= Why::MATERIAL;
            }
        }
        let all_mats: Vec<Id> = if self.first {
            state.materials.keys().copied().collect()
        } else {
            Vec::new()
        };
        let mats: &[Id] = if self.first {
            &all_mats
        } else {
            &delta.materials_upserted
        };
        for &id in mats {
            if let Some(m) = state.materials.get(&id) {
                let key = (m.status, m.shader);
                if self.materials.get(&id) != Some(&key) {
                    self.materials.insert(id, key);
                    why |= Why::MATERIAL;
                }
            }
        }
        let all_shs: Vec<Id> = if self.first {
            state.shaders.keys().copied().collect()
        } else {
            Vec::new()
        };
        let shs: &[Id] = if self.first {
            &all_shs
        } else {
            &delta.shaders_upserted
        };
        for &id in shs {
            if let Some(sh) = state.shaders.get(&id) {
                let key = (sh.status, sh.builtin.clone(), sh.hash);
                if self.shaders.get(&id) != Some(&key) {
                    self.shaders.insert(id, key);
                    why |= Why::MATERIAL;
                }
            }
        }
        let all_texs: Vec<Id> = if self.first {
            state.textures.keys().copied().collect()
        } else {
            Vec::new()
        };
        let texs: &[Id] = if self.first {
            &all_texs
        } else {
            &delta.textures_upserted
        };
        for &id in texs {
            if let Some(t) = state.textures.get(&id) {
                // render-stream/16: a proxy's target is what its draws bind (`proxy_hop`), so a
                // re-pointed proxy re-walks like a changed canvas texture.
                if matches!(t.kind, TextureKind::Canvas | TextureKind::Proxy)
                    && self.canvas_textures.get(&id) != Some(t)
                {
                    self.canvas_textures.insert(id, t.clone());
                    why |= Why::MATERIAL;
                }
            }
        }
        // A later wire entry may claim an id previously used by a substitute. Free that
        // substitute before the wire texture uploads into its id, then allocate another id.
        if self.loading_placeholder == LoadingPlaceholder::Preview {
            self.retire_preview_collisions(state);
        }
        let mut resized = self.sync_textures(state, delta, payloads, frozen_tex);
        if self.loading_placeholder == LoadingPlaceholder::Preview {
            resized.extend(self.sync_previews(state, payloads));
        }
        if !self.restore_resized.is_empty() {
            resized.append(&mut self.restore_resized);
            resized.sort_unstable();
            resized.dedup();
        }
        self.frozen_res = frozen_res;
        // G8kb: the kept map after this transaction's residency (restored below, as mesh_res).
        let kept = std::mem::take(&mut self.kept);
        let delivery = self.delivery.clone();
        let previews = std::mem::take(&mut self.preview_gpu);
        let tables = TableView {
            state,
            payloads,
            meshes: &mesh_res,
            delivery: &delivery,
            kept: &kept,
            loading_placeholder: self.loading_placeholder,
            previews: &previews,
        };
        if !resized.is_empty() {
            why |= Why::TEXTURE_SIZE;
        }
        // G7s: a program registered or replaced decides blends, light modes and bindings.
        if std::mem::take(&mut self.programs_dirty) {
            why |= Why::MATERIAL;
            self.programs_changed = true;
        }
        prof::add(prof::TEXTURE_SYNC, t);
        let t = prof::start();
        self.note_shader_refusals(state);
        {
            let named_materials = self.names.named_materials(state);
            let named_shaders = self.names.named_shaders(state);
            let programs = &self.programs;
            self.material_counts = self.material_residency.apply(
                state,
                delta,
                self.first,
                &named_materials,
                &named_shaders,
                |_, hash| {
                    matches!(
                        programs.get(&hash),
                        Some(ProgramEntry::Refused {
                            reason: "shader-withheld",
                            ..
                        })
                    )
                },
                self.sabotage.stale_param,
            );
        }
        if self.sabotage.stale_param {
            let named = self.names.named_materials(state);
            self.stale_params.retain(|mid, _| named.contains(mid));
            for mid in named {
                if let Some(m) = state.materials.get(&mid) {
                    self.stale_params
                        .entry(mid)
                        .or_insert_with(|| m.params.clone());
                }
            }
        }

        prof::add(prof::MATERIALS, t);
        let t = prof::start();
        let lower0 = prof::get(prof::LOWER);
        // TAG2: removed items leave the override table, and the log when an extension listens.
        // FRZ-HOOK: a held item's removal was filtered out above, so its entry stays.
        if !self.overrides.is_empty() {
            for id in removed {
                self.overrides.remove(id);
            }
        }
        if let Some(log) = self.removed_log.as_mut() {
            log.extend_from_slice(removed);
        }
        // Removed items.
        for id in removed {
            if let Some(rec) = self.items.remove(id) {
                self.items_epoch += 1;
                self.free_rows.push(rec.row);
                self.vertex_holes += rec.vcap;
                self.stats.freed += 1;
                why |= Why::ITEM_REMOVED;
            }
            self.back_buffer_items.remove(id);
            self.group_owners.remove(id);
            if self.group_quads.remove(id).is_some() {
                self.vertex_holes += 4;
            }
        }
        // A fresh applier adopts whatever the state holds; FRZ-HOOK: an unfreeze re-reads every
        // item, so the held records that left the state are dropped here too.
        if self.first || reconcile {
            // FRZ-HOOK: the held records of a root still frozen stay (`sync_frozen` kept them).
            let stale: Vec<Id> = self
                .items
                .keys()
                .filter(|id| {
                    !(state.items.contains_key(id) && self.is_member(**id)
                        || hold_frozen && self.frozen.contains_key(id))
                })
                .copied()
                .collect();
            for id in stale {
                if let Some(log) = self.removed_log.as_mut() {
                    log.push(id);
                }
                self.overrides.remove(&id);
                let rec = self.items.remove(&id).unwrap();
                // Released frozen records may still be attached: rebuild the draw list.
                why |= Why::ITEM_REMOVED;
                self.items_epoch += 1;
                self.free_rows.push(rec.row);
                self.back_buffer_items.remove(&id);
                self.group_owners.remove(&id);
                if self.group_quads.remove(&id).is_some() {
                    self.vertex_holes += 4;
                }
            }
        }

        // FRZ-HOOK: a held record is (re)built from the state below on a fresh applier's first
        // apply, an unfreeze's reconcile, or under `frozen-still-applies`.
        if frozen && (self.first || reconcile || self.ov_sabotage.frozen_still_applies) {
            self.frozen_res_dirty = true;
        }
        // Upserted items: classify (the ids listed above, before any removal: a fresh applier's
        // stale ids are not in the state).
        let mut moved: Vec<Id> = Vec::new();
        let mut content_walk = false;
        // I4: a re-lowering of a group owner, or one in a group's subtree that changed its rect.
        let mut group_content = false;
        for &id in upserted {
            let Some(it) = state.items.get(&id) else {
                continue;
            };
            if it.canvas_group.is_some() || it.copy_to_backbuffer.is_some() {
                self.back_buffer_items.insert(id);
            } else {
                self.back_buffer_items.remove(&id);
            }
            if it.canvas_group.is_some() {
                self.group_owners.insert(id);
            } else {
                self.group_owners.remove(&id);
            }
            // G7o3: one record lookup per item (two when its content is re-lowered).
            let Some(rec) = self.items.get_mut(&id) else {
                let (lowered, tex_sizes, mesh_versions) = self.lower_item(it, &tables);
                self.stats.relowered += 1;
                let row = self.alloc_row();
                let mut rec = ItemRec {
                    row,
                    content_version: it.content_version,
                    has_commands: !it.commands.list.is_empty(),
                    lowered,
                    vstart: 0,
                    vcap: 0,
                    key: StructKey::of(it),
                    xform: it.xform,
                    modulate: it.modulate,
                    self_modulate: it.self_modulate,
                    tex_sizes,
                    mesh_versions,
                    walked: 0,
                    final_xform: geom::IDENTITY,
                    draw_xform: geom::IDENTITY,
                    child_modulate: WHITE,
                    canvas_modulate: WHITE,
                    canvas: 0,
                    unshaded: false,
                    program_bound: false,
                    screen: None,
                    clip_shadow: it.clip,
                    clip_eff: it.clip,
                    scissor: None,
                    on_screen: false,
                    lowered_at: self.serial,
                    attach_at: (0, 0),
                };
                Self::place_vertices(&mut self.list, &mut rec, &mut self.vertex_holes);
                self.deps
                    .note(id, None, (&rec.lowered, &rec.tex_sizes, &rec.mesh_versions));
                self.items.insert(id, rec);
                self.items_epoch += 1;
                self.stats.created += 1;
                self.count_commands(it);
                why |= Why::ITEM_ADDED;
                continue;
            };
            {
                rec.has_commands = !it.commands.list.is_empty();
                let content_changed = rec.content_version != it.content_version;
                {
                    // clip-before-clear's model (fixtures/gate3/make_expected.py
                    // `receiver_clip`): a wire change sets the clip, a content change clears it.
                    let before = rec.clip_eff;
                    if it.clip != rec.clip_shadow {
                        rec.clip_shadow = it.clip;
                        rec.clip_eff = it.clip;
                    }
                    if content_changed {
                        rec.clip_eff = false;
                    }
                    if self.sabotage.clip_before_clear && rec.clip_eff != before {
                        why |= Why::ORDER_KEY;
                    }
                }
                // The order key and the transform (neither depends on the content).
                if !rec.key.matches(it) {
                    rec.key = StructKey::of(it);
                    why |= Why::ORDER_KEY;
                }
                if rec.xform != it.xform
                    || rec.modulate != it.modulate
                    || rec.self_modulate != it.self_modulate
                {
                    rec.xform = it.xform;
                    rec.modulate = it.modulate;
                    rec.self_modulate = it.self_modulate;
                    moved.push(id);
                }
                if content_changed {
                    self.count_commands(it);
                    let (lowered, tex_sizes, mesh_versions) = self.lower_item(it, &tables);
                    self.stats.relowered += 1;
                    let rec = self.items.get_mut(&id).unwrap();
                    if content_needs_walk(&self.viewport, self.walk_serial, it, rec, &lowered) {
                        content_walk = true;
                    }
                    if !group_content
                        && relowering_reaches_group(
                            &self.group_owners,
                            state,
                            it,
                            &rec.lowered,
                            &lowered,
                        )
                    {
                        group_content = true;
                    }
                    // Any other change of shape needs only the index buffer and draw table
                    // re-assembled; the same shape is rewritten in place.
                    let same = lowered.same_shape(&rec.lowered);
                    rec.lowered_at = self.serial;
                    self.deps
                        .note(id, Some(rec), (&lowered, &tex_sizes, &mesh_versions));
                    Self::install_lowering(&mut self.spare, rec, lowered, tex_sizes, mesh_versions);
                    self.items_epoch += 1;
                    rec.content_version = it.content_version;
                    let moved_range =
                        Self::place_vertices(&mut self.list, rec, &mut self.vertex_holes);
                    Self::sync_row_flags(&mut self.list, rec, self.walk_serial, &mut self.stats);
                    if same && !moved_range {
                        self.stats.relowered_in_place += 1;
                    } else {
                        why |= Why::CONTENT_SHAPE;
                    }
                }
            }
        }

        prof::add(prof::CLASSIFY, t);
        prof::sub(prof::CLASSIFY, prof::get(prof::LOWER) - lower0);
        let t = prof::start();
        let lower0 = prof::get(prof::LOWER);
        // Dependencies: texture sizes and mesh versions an existing lowering used, and the meshes
        // whose resident geometry changed.
        let dep_mesh_changed = !delta.meshes_upserted.is_empty()
            || !delta.meshes_removed.is_empty()
            || !mesh_res.changed.is_empty()
            || !delta.multimeshes_upserted.is_empty()
            || !delta.multimeshes_removed.is_empty()
            || !delta.particles_upserted.is_empty()
            || !delta.particles_removed.is_empty()
            || payloads.particles.membership != self.pt_membership;
        let membership_changed = payloads.particles.membership != self.pt_membership;
        self.pt_membership = payloads.particles.membership;
        // None also re-lowers texture-table changes with no resident size change: pending
        // diffuse/white transitions and repoints whose new dependency is still pending.
        // White retains size-only dependency invalidation.
        let dep_texture_changed = self.loading_placeholder != LoadingPlaceholder::White
            && (!delta.textures_upserted.is_empty() || !delta.textures_removed.is_empty());
        let book_dirty = self
            .flipbooks
            .as_mut()
            .map_or_else(Vec::new, |books| std::mem::take(&mut books.dirty));
        if !resized.is_empty() || dep_mesh_changed || dep_texture_changed || !book_dirty.is_empty() {
            let serial = self.serial;
            self.deps.maybe_rebuild(&self.items);
            // PH2: the dependents of what changed (`DepIndex`), else (the oracle) every item; each
            // checked with the same test.
            let candidates: Option<Vec<Id>> = (!self.always_scan_dependencies).then(|| {
                let d = &mut self.deps;
                let mut c: Vec<Id> = Vec::new();
                if !self.skip_dep_textures {
                    for t in resized
                        .iter()
                        .chain(&delta.textures_upserted)
                        .chain(&delta.textures_removed)
                        .chain(&d.pending_tex)
                    {
                        if let Some(users) = d.tex.get(t) {
                            c.extend_from_slice(users);
                        }
                    }
                }
                d.pending_tex.clear();
                for m in delta
                    .meshes_upserted
                    .iter()
                    .chain(&delta.meshes_removed)
                    .chain(&mesh_res.changed)
                {
                    if let Some(users) = d.mesh.get(m) {
                        c.extend_from_slice(users);
                    }
                }
                if !delta.meshes_upserted.is_empty()
                    || !delta.meshes_removed.is_empty()
                    || !mesh_res.changed.is_empty()
                    || !delta.multimeshes_upserted.is_empty()
                    || !delta.multimeshes_removed.is_empty()
                    || !delta.particles_upserted.is_empty()
                    || !delta.particles_removed.is_empty()
                    || membership_changed
                {
                    c.extend_from_slice(&d.instanced);
                }
                c.sort_unstable();
                c.dedup();
                c
            });
            let items = &self.items;
            let listed: Box<dyn Iterator<Item = (&Id, &ItemRec)>> = match &candidates {
                Some(c) => Box::new(c.iter().filter_map(|id| items.get_key_value(id))),
                None => Box::new(items.iter()),
            };
            let listed: Box<dyn Iterator<Item = (&Id, &ItemRec)>> = if static_active {
                Box::new(listed.filter(|(id, _)| !self.static_holds(**id)))
            } else {
                listed
            };
            let mut stale: Vec<Id> = listed
                .filter(|(_, rec)| rec.lowered_at != serial)
                .filter(|(_, rec)| {
                    rec.tex_sizes.iter().any(|(t, s)| {
                        resized.contains(t)
                            || lower::Tables::texture_size(&tables, *t) != *s
                            // None must refresh availability and diffuse/proxy dependencies even
                            // when the old and new drawable sizes are both absent.
                            || (dep_texture_changed
                                && (delta.textures_upserted.contains(t)
                                    || delta.textures_removed.contains(t)))
                    }) || rec.mesh_versions.iter().any(|(m, v)| {
                        state.meshes.get(m).map(|e| e.version).unwrap_or(-1) != *v
                            || mesh_res.changed.contains(m)
                    }) || rec
                        .lowered
                        .multimesh_deps
                        .iter()
                        .any(|(m, k)| lower::Tables::multimesh_key(&tables, *m) != Some(*k))
                        || rec
                            .lowered
                            .particles_deps
                            .iter()
                            .any(|(p, k)| lower::Tables::particles_key(&tables, *p) != Some(*k))
                })
                .map(|(id, _)| *id)
                .collect();
            if !book_dirty.is_empty() {
                stale.extend(book_dirty.into_iter().filter(|id| {
                    items.get(id).is_some_and(|rec| rec.lowered_at != serial)
                        && !(hold_frozen && self.frozen.contains_key(id))
                        && !(static_active && self.static_holds(*id))
                }));
                stale.sort_unstable();
                stale.dedup();
            }
            for id in stale {
                let Some(it) = state.items.get(&id) else {
                    continue;
                };
                // FRZ-HOOK: a held record re-lowered here draws other resources.
                if frozen && self.frozen.contains_key(&id) {
                    self.frozen_res_dirty = true;
                }
                let (lowered, tex_sizes, mesh_versions) = self.lower_item(it, &tables);
                self.stats.relowered += 1;
                // G7o2: a dependency's new geometry or texel size re-lowers like a content change
                // (in place when the shape holds, else re-assembled); only what the walk reads
                // of the content re-walks (`content_needs_walk`).
                let rec = self.items.get_mut(&id).unwrap();
                if content_needs_walk(&self.viewport, self.walk_serial, it, rec, &lowered) {
                    content_walk = true;
                    why |= Why::DEPENDENCY;
                }
                if !group_content
                    && relowering_reaches_group(
                        &self.group_owners,
                        state,
                        it,
                        &rec.lowered,
                        &lowered,
                    )
                {
                    group_content = true;
                }
                let same = lowered.same_shape(&rec.lowered);
                rec.lowered_at = self.serial;
                self.deps
                    .note(id, Some(rec), (&lowered, &tex_sizes, &mesh_versions));
                Self::install_lowering(&mut self.spare, rec, lowered, tex_sizes, mesh_versions);
                self.items_epoch += 1;
                let moved_range = Self::place_vertices(&mut self.list, rec, &mut self.vertex_holes);
                Self::sync_row_flags(&mut self.list, rec, self.walk_serial, &mut self.stats);
                if same && !moved_range {
                    self.stats.relowered_in_place += 1;
                } else {
                    why |= Why::CONTENT_SHAPE;
                }
            }
        } else if !self.always_scan_dependencies {
            // PH2: kept for the next pass that runs (`DepIndex::pending_tex`).
            let d = &mut self.deps;
            d.pending_tex.extend(&delta.textures_upserted);
            d.pending_tex.extend(&delta.textures_removed);
            if d.pending_tex.len() > 4096 {
                d.pending_tex.sort_unstable();
                d.pending_tex.dedup();
            }
        }

        self.preview_gpu = previews;
        prof::add(prof::DEPENDENCY, t);
        prof::sub(prof::DEPENDENCY, prof::get(prof::LOWER) - lower0);
        let t = prof::start();
        // Canvases: order facts re-walk; a transform or modulate change moves the canvas's rows.
        let mut moved_canvases: Vec<Id> = Vec::new();
        for id in &delta.canvases_removed {
            if self.canvases.remove(id).is_some() {
                self.stats.freed += 1;
                why |= Why::CANVAS;
            }
        }
        let all_cans: Vec<Id> = if self.first {
            state.canvases.keys().copied().collect()
        } else {
            Vec::new()
        };
        let cans: &[Id] = if self.first {
            &all_cans
        } else {
            &delta.canvases_upserted
        };
        for &id in cans {
            let Some(c) = state.canvases.get(&id) else {
                continue;
            };
            // A surface applier follows only the canvases its rows name.
            if !self.draws_canvas(id) {
                continue;
            }
            if !c.root {
                // rs_applier.gd `_apply_canvas`: an attach or a remove is one call; an attached
                // canvas whose (layer, sublayer) differs from what was last set (a fresh attach
                // starts at (0, 0), rv.cpp:1264-1266) is one stacking set.
                let old = self.canvases.get(&id);
                let was = old.is_some_and(|o| o.attached);
                if c.attached != was {
                    self.stats.canvas_attach += 1;
                }
                let prior = match old {
                    Some(o) if was => (o.layer, o.sublayer),
                    _ => (0, 0),
                };
                if c.attached
                    && (c.layer, c.sublayer) != prior
                    && !self.sabotage.ignore_canvas_stacking
                {
                    self.stats.canvas_stacking_sets += 1;
                }
            }
            match self.canvases.get(&id) {
                Some(old) if old == c => {}
                Some(old)
                    if old.attached == c.attached
                        && old.layer == c.layer
                        && old.sublayer == c.sublayer
                        && old.items == c.items
                        && old.root == c.root =>
                {
                    moved_canvases.push(id);
                    self.canvases.insert(id, c.clone());
                }
                _ => {
                    if self.canvases.insert(id, c.clone()).is_none() && !c.root {
                        self.stats.created += 1;
                        self.stats.canvases_created += 1;
                    }
                    why |= Why::CANVAS;
                }
            }
        }

        if self.vertex_holes as usize > self.list.vertices.len() / 2 && self.vertex_holes > 4096 {
            self.compact();
            why |= Why::COMPACT;
        }

        // Content changes of shape alone keep the walk's results (attach list, rows): only the
        // index buffer and the draw table are re-assembled (G7a's incremental structural apply).
        // TAG2: a table changed since it was last composed: its subtrees move with this
        // transaction's. Changes to visibility, clip outsets or raise require a walk.
        let ov_changed = std::mem::take(&mut self.ov_changed);
        if std::mem::take(&mut self.ov_walk) {
            why |= Why::OVERRIDE;
        }
        if self.census_text {
            self.force_walk = true;
        }
        if std::mem::take(&mut self.force_walk) {
            why |= Why::CANVAS;
        }
        let mut walk = why & !Why::CONTENT_SHAPE != 0 || content_walk || self.always_walk;
        if !walk && self.has_removed_frozen_members(state) {
            why |= Why::MOVE_FALLBACK;
            walk = true;
        }
        if !walk && self.back_buffer_always_walks && !self.back_buffer_items.is_empty() {
            why |= Why::BACK_BUFFER;
            walk = true;
        }
        if !walk {
            // Rows only: a moved canvas moves its top-level items' subtrees.
            let mut roots: Vec<Id> = Vec::new();
            for c in &moved_canvases {
                if let Some(canvas) = state.canvases.get(c) {
                    roots.extend(canvas.items.iter().copied());
                }
            }
            roots.extend(moved);
            roots.extend(ov_changed);
            // I4: what a canvas group's walk results read moved or changed rect.
            if group_content || moves_reach_group(&self.group_owners, state, &roots) {
                why |= Why::BACK_BUFFER;
                walk = true;
                roots.clear();
            }
            self.move_attach = false;
            self.in_apply = true;
            for id in roots {
                if !self.move_subtree(state, id) {
                    // A clip or the alpha cut changed with the move: fall back to the walk.
                    why |= Why::MOVE_FALLBACK;
                    walk = true;
                    break;
                }
            }
            self.in_apply = false;
            if !walk && std::mem::take(&mut self.move_attach) {
                why |= Why::MOVE_ATTACH;
            }
        }
        prof::add(prof::CLASSIFY, t);
        self.stats.why = why;
        self.stats.back_buffer_items = self.back_buffer_items.len() as u32;
        let mut assembled = walk || why != 0;
        if assembled {
            #[cfg(not(target_arch = "wasm32"))]
            let t0 = std::time::Instant::now();
            let t = prof::start();
            if walk {
                self.walk(state);
            } else {
                self.stats.reassembled = true;
            }
            prof::add(prof::WALK, t);
            #[cfg(not(target_arch = "wasm32"))]
            let t1 = std::time::Instant::now();
            let t = prof::start();
            if self.loading_placeholder != LoadingPlaceholder::White {
                self.refresh_bindings(state, delta, &resized, payloads);
            }
            self.assemble(state);
            prof::add(prof::ASSEMBLE, t);
            #[cfg(not(target_arch = "wasm32"))]
            {
                self.stats.walk_us = (t1 - t0).as_secs_f64() * 1e6;
                self.stats.assemble_us = t1.elapsed().as_secs_f64() * 1e6;
            }
        }
        let t = prof::start();
        if self.loading_placeholder == LoadingPlaceholder::White {
            self.refresh_bindings(state, delta, &resized, payloads);
        } else if !assembled && self.refresh_bindings(state, delta, &resized, payloads) {
            self.assemble(state);
            assembled = true;
            self.stats.reassembled = true;
        }
        prof::add(prof::BINDINGS, t);
        self.write_instances(state, payloads);
        self.first = false;
        self.meshes = mesh_res;
        self.kept = kept;
        if static_active {
            if std::mem::take(&mut self.static_render.environment_invalidated)
                || self.static_range_invalidated()
            {
                self.static_render.reentry = true;
                self.apply(state, &TxDelta::default(), payloads);
                self.static_render.reentry = false;
                return &self.stats;
            }
            assembled |= self.bake_static(state, payloads);
        }
        // The frame's rows, vertices and instances are final: the cover walk reads them, and the
        // dirty ranges (before they are merged across gaps) for what it remembers.
        let culled_changed = self.request_cover(assembled);
        if !self.cover.deferred {
            self.coalesce_dirty();
        }
        self.stats.vertex_count = self.list.vertices.len() as u32;
        self.stats.index_count = self.list.indices.len() as u32;
        if !self.cover.deferred {
            self.stats.emitted_draws = self.list.draws.len() as u32;
            // G7o4: only `assemble` and the cover walk write the draws, so the merged count is kept
            // until one of them changes them.
            if assembled || culled_changed || self.expected_calls.is_none() {
                self.expected_calls = Some(self.list.merged_draw_count() as u32);
            }
            self.stats.expected_calls = self.expected_calls.unwrap_or(0);
        }
        // render-stream/16: the surfaces this frame reaches (nothing without a viewport).
        if self.surface.is_none() && (self.surfaces.is_some() || !state.viewports.is_empty()) {
            // The assembled table is a superset of the covered table. Only a non-empty
            // sampled set needs an early settle to compute the exact surface closure.
            if self.cover_due() {
                self.cover_unswap();
                let mut sampled = Vec::new();
                surfaces::sampled(&self.list, &self.surface_aliases, &mut sampled);
                if !sampled.is_empty() {
                    self.settle_cover();
                }
            }
            // Each surface applier's apply adds to the same phases as the root's.
            self.apply_surfaces(state, delta, payloads);
        }
        &self.stats
    }

    // ------------------------------------------------------------------------------- the walk

    fn walk_canvas(&self, canvas: &Canvas, layer: i64, sublayer: i64, xform: Xform) -> WalkCanvas {
        WalkCanvas {
            id: canvas.id,
            layer,
            sublayer,
            xform,
            modulate: if canvas.root && self.sabotage.ignore_canvas_modulate {
                WHITE
            } else {
                canvas.modulate
            },
        }
    }

    fn walk(&mut self, state: &ResolvedState) {
        self.stats.structural = true;
        self.parking = !self.move_walks && self.back_buffer_items.is_empty();
        self.attach.clear();
        if !self.static_cache.is_empty() {
            for bake in self.static_render.bakes.values_mut() {
                bake.attached = false;
            }
        }
        self.static_render.order_offset = 0;
        self.walk_keys.clear();
        self.walk_serial += 1;
        self.groups.clear();
        let vp = self.viewport;
        let held = self.frozen_walk(state);
        // The canvases this viewport draws, with their (layer, sublayer) and transform: the root's
        // attached canvases, or (render-stream/16) a surface's `canvases` rows.
        let mut canvases: Vec<(&Canvas, i64, i64, Xform)> = match &self.surface {
            None => state
                .canvases
                .values()
                .filter(|c| c.attached)
                .map(|c| (c, c.layer, c.sublayer, geom::mul(&vp.global_xform, &c.xform)))
                .collect(),
            Some(sv) => sv
                .rows
                .iter()
                .filter_map(|r| {
                    let c = state.canvases.get(&r.canvas)?;
                    Some((c, r.layer, r.sublayer, geom::mul(&vp.global_xform, &r.xform)))
                })
                .collect(),
        };
        if self.sabotage.ignore_canvas_stacking {
            canvases.sort_by_key(|c| c.0.id);
        } else {
            canvases.sort_by_key(|c| (c.1, c.2, c.0.id));
        }
        if canvases
            .windows(2)
            .any(|w| (w[0].1, w[0].2) == (w[1].1, w[1].2))
        {
            self.note(ApplyShortcut::TieAppendOrder.as_str(), 1);
        }
        // G7o3: every item's children in draw order, looked up once, on one stack (a call's
        // children sit above its caller's).
        let mut stack: Vec<(Id, &Item)> = Vec::new();
        for (canvas, layer, sublayer, canvas_xf) in canvases {
            let start = self.attach.len();
            let cv = self.walk_canvas(canvas, layer, sublayer, canvas_xf);
            let (from, to) = self.children_into(
                state,
                &held,
                crate::state::Parent {
                    kind: crate::state::ParentKind::Canvas,
                    id: canvas.id,
                },
                &canvas.items,
                &mut stack,
            );
            // TAG2: the table is looked at once per walk, never per item: an empty table walks
            // the instance without it.
            let ov = !self.overrides.is_empty();
            for k in from..to {
                let (child, it) = stack[k];
                self.cull(
                    state, &held, child, it, &canvas_xf, None, WHITE, 0, None, &cv, &mut stack, ov,
                    false, false,
                );
            }
            stack.truncate(from);
            // Unraised items precede raised ones. Within each band sort by z, then attach order.
            if !self.sabotage.ignore_z && self.attach[start..].windows(2).any(|w| w[0].z > w[1].z) {
                // The stable sort without its scratch allocation: (z, attach order) is unique.
                self.attach[start..].sort_unstable_by_key(|a| (a.z, a.order));
            }
        }
        self.record_attach_positions();
        // CG3: a synthesized group rect no owner draws any more gives its vertices back.
        if !self.group_quads.is_empty() {
            let groups = &self.groups;
            let before = self.group_quads.len();
            self.group_quads
                .retain(|id, _| groups.get(id).is_some_and(|g| g.synth));
            self.vertex_holes += 4 * (before - self.group_quads.len()) as u32;
        }
        // Release unused bindings by slot: this orders dirty ranges, change reports and the
        // free-slot stack independently of the binding map's per-process hash seed.
        let mut gone: Vec<(u32, BindingKey)> = self
            .binding_slots
            .iter()
            .filter(|(k, _)| !self.walk_keys.contains(k))
            .map(|(&key, &slot)| (slot, key))
            .collect();
        gone.sort_unstable_by_key(|(slot, _)| *slot);
        for (_, key) in gone {
            if let Some(slot) = self.binding_slots.remove(&key) {
                self.binding_keys[slot as usize] = None;
                self.list.set_binding(slot, Binding::default());
                self.free_slots.push(slot);
                // A released slot is logged too (program 0): its values no longer draw.
                self.bindings_changed.push(slot);
            }
        }
    }

    /// The binding slot of `key`, allocated on first use (a walk-time call).
    fn binding_slot(&mut self, key: BindingKey) -> u32 {
        self.walk_keys.insert(key);
        if let Some(slot) = self.binding_slots.get(&key) {
            return *slot;
        }
        let slot = self.free_slots.pop().unwrap_or_else(|| {
            self.binding_keys.push(None);
            self.binding_keys.len() as u32 - 1
        });
        self.binding_keys[slot as usize] = Some(key);
        self.binding_slots.insert(key, slot);
        slot
    }

    /// Typed refusals: the first time each named custom shader (id, hash) is drawn without its
    /// code (receiver.gd `_withheld_reported`, once per shader and hash).
    fn note_shader_refusals(&mut self, state: &ResolvedState) {
        for sid in self.names.named_shaders(state) {
            let Some(hash) = state.shaders.get(&sid).and_then(|s| s.hash) else {
                continue;
            };
            if let Some(ProgramEntry::Refused { reason, detail }) = self.programs.get(&hash) {
                if self.refusals_reported.insert((sid, hash)) {
                    self.shader_refusals.push(ShaderRefusal {
                        shader: sid,
                        hash,
                        reason,
                        detail: detail.clone(),
                    });
                }
            }
        }
    }

    /// Every live binding's values from the current state (`Binding`'s contract): the program's
    /// uniforms from the material's parameters (its instance uniforms from the item's), its
    /// samplers from a texture parameter, else the shader's default texture, else white, and the
    /// canvas modulate unless the code is unshaded. Only slots whose values differ are dirtied.
    ///
    /// MRA: a binding's values read its program, its material, its item's instance parameters,
    /// its material's shader (default textures), its canvas (modulate, transform) and the
    /// entries and residency of the textures it samples. Every slot is recomputed on a fresh
    /// applier, when a program, shader or canvas changed, or under `stale-param`; else only a
    /// new or re-keyed slot, one whose material or item the transaction upserted or removed, and
    /// one that reads a texture the transaction upserted or removed or whose residency changed
    /// (`resized`, which `sync_textures` fills for every resident image or placeholder that
    /// appeared, went or changed kind or size).
    fn refresh_bindings(
        &mut self,
        state: &ResolvedState,
        delta: &TxDelta,
        resized: &[Id],
        payloads: &PayloadStore,
    ) -> bool {
        #[cfg(test)]
        {
            self.binding_refreshes += 1;
        }
        match self.loading_placeholder {
            LoadingPlaceholder::White => self.refresh_bindings_with::<0>(state, delta, resized, payloads),
            LoadingPlaceholder::None => self.refresh_bindings_with::<1>(state, delta, resized, payloads),
            LoadingPlaceholder::Preview => self.refresh_bindings_with::<2>(state, delta, resized, payloads),
        }
    }

    // Specialize the binding loop so White never allocates, reads or writes pending slots,
    // and never resolves the additional pending-image dependencies per sampler.
    fn refresh_bindings_with<const MODE: u8>(
        &mut self,
        state: &ResolvedState,
        delta: &TxDelta,
        resized: &[Id],
        payloads: &PayloadStore,
    ) -> bool {
        let mut pending_changed = false;
        let all = self.first
            || self.always_refresh_bindings
            || std::mem::take(&mut self.programs_changed)
            || self.sabotage.stale_param
            || !delta.shaders_upserted.is_empty()
            || !delta.shaders_removed.is_empty()
            || !delta.canvases_upserted.is_empty()
            || !delta.canvases_removed.is_empty();
        let has = |list: &[Id], id: Id| list.binary_search(&id).is_ok();
        let mut textures: Vec<Id> = Vec::new();
        if !all {
            textures.extend(&delta.textures_upserted);
            textures.extend(&delta.textures_removed);
            textures.extend(resized);
            if MODE != 0 {
                // A local redraw may precede the apply that consumes restore invalidation.
                textures.extend(&self.restore_resized);
            }
            textures.sort_unstable();
            textures.dedup();
        }
        if self.binding_inputs.len() < self.binding_keys.len() {
            self.binding_inputs.resize(self.binding_keys.len(), None);
        }
        self.cover.alpha_zero.resize(self.binding_keys.len(), false);
        if MODE != 0 {
            self.binding_pending.resize(self.binding_keys.len(), false);
        }
        let mut live = 0u32;
        for slot in 0..self.binding_keys.len() as u32 {
            let Some(key) = self.binding_keys[slot as usize] else {
                self.binding_inputs[slot as usize] = None;
                self.cover.alpha_zero[slot as usize] = false;
                if MODE != 0 {
                    self.binding_pending[slot as usize] = false;
                }
                continue;
            };
            live += 1;
            let stale = all
                || self
                    .tween_material_dirty
                    .binary_search(&key.material)
                    .is_ok()
                || match &self.binding_inputs[slot as usize] {
                    None => true,
                    Some((k, texs)) => {
                        *k != key
                            || (!self.skip_binding_refresh
                                && has(&delta.materials_upserted, key.material))
                            || has(&delta.materials_removed, key.material)
                            || key.item.is_some_and(|i| {
                                has(&delta.items_upserted, i) || has(&delta.items_removed, i)
                            })
                            || texs.iter().any(|t| has(&textures, *t))
                    }
                };
            if !stale {
                continue;
            }
            let Some(ProgramEntry::Ready(info)) = self.programs.get(&key.hash) else {
                self.binding_inputs[slot as usize] = Some((key, Vec::new()));
                self.cover.alpha_zero[slot as usize] = false;
                if MODE != 0 {
                    self.binding_pending[slot as usize] = false;
                }
                continue;
            };
            let (binding, texs, pending) = self.binding_of::<MODE>(state, &key, info, payloads);
            if MODE != 0 && self.binding_pending[slot as usize] != pending {
                self.binding_pending[slot as usize] = pending;
                pending_changed = true;
            }
            // Named sampler formats are binding facts. TEXTURE varies per draw, so the
            // evaluator leaves it unbounded; no pixel data is read for this proof.
            let formats: Vec<_> = binding
                .samplers
                .iter()
                .map(|s| {
                    let format = if gsw_canvas_draw_list::default_texture_texel(s.texture).is_some() {
                        Some("RGBA8".to_string())
                    } else {
                        self.resident.get(&s.texture).and_then(|r| match r.kind {
                            TextureKind::Placeholder => Some("RGBA8".to_string()),
                            TextureKind::Image => Some(r.format.clone()),
                            _ => None,
                        })
                    };
                    (s.name.to_string(), format)
                })
                .collect();
            self.cover.alpha_zero[slot as usize] = self.cover.alpha_ranges.prove(
                key.hash,
                payloads.shaders.get(&key.hash).map(String::as_str),
                &binding,
                &formats,
            );
            self.binding_inputs[slot as usize] = Some((key, texs));
            if self.list.set_binding(slot, binding) {
                self.bindings_changed.push(slot);
            }
        }
        self.tween_material_dirty.clear();
        self.stats.bindings = live;
        self.stats.bindings_changed = self.bindings_changed.len() as u32;
        pending_changed
    }

    /// One binding's values, and the texture ids they read (see [`Applier::refresh_bindings`]).
    fn binding_of<const MODE: u8>(
        &self,
        state: &ResolvedState,
        key: &BindingKey,
        info: &ProgramInfo,
        payloads: &PayloadStore,
    ) -> (Binding, Vec<Id>, bool) {
        let material = state.materials.get(&key.material);
        let params: &[Param] = if self.sabotage.stale_param {
            self.stale_params
                .get(&key.material)
                .map(|p| p.as_slice())
                .unwrap_or(&[])
        } else {
            material.map(|m| m.params.as_slice()).unwrap_or(&[])
        };
        let instance: &[Param] = key
            .item
            .and_then(|i| state.items.get(&i))
            .map(|it| it.instance_params.as_slice())
            .unwrap_or(&[]);
        // MRA: one lookup table per binding, not a scan of the parameters per uniform.
        let by_name = ParamIndex::new(params);
        let uniforms = info
            .uniforms
            .iter()
            .map(|d| {
                let host = if d.instance {
                    programs::param(instance, &d.name)
                } else {
                    by_name.get(&d.name)
                };
                let effective = if d.instance {
                    None
                } else {
                    host.and_then(|p| self.tweens.materials.effective(key.material, p))
                };
                Uniform {
                    name: d.name.clone(),
                    value: programs::uniform_value(d, effective.as_ref().or(host)),
                }
            })
            .collect();
        let mut texs: Vec<Id> = Vec::new();
        let mut pending = false;
        let shader = material
            .and_then(|m| m.shader)
            .and_then(|s| state.shaders.get(&s));
        let samplers: Vec<SamplerUniform> = info
            .samplers
            .iter()
            .map(|s| {
                let wire = match by_name.get(&s.name).map(|p| &p.value) {
                    Some(crate::state::ParamValue::Tex(t)) => Some(*t),
                    _ => shader.and_then(|sh| {
                        sh.default_textures
                            .iter()
                            .find(|d| *d.name == *s.name && d.index == 0)
                            .map(|d| d.tex)
                    }),
                };
                // P3-TM: an unset sampler takes GLES3's default for its hint
                // (material_storage.cpp:928-953). A canvas texture samples its diffuse; a set
                // texture that is not resident draws white, as GLES3 draws a texture it cannot
                // resolve.
                let Some(wire) = wire else {
                    return SamplerUniform {
                        name: s.name.clone(),
                        texture: s.default,
                        sampler: 0,
                    };
                };
                texs.push(wire);
                if MODE != 0 {
                    let resolved = match state.textures.get(&wire) {
                        Some(t) if t.kind == TextureKind::Canvas => {
                            t.canvas.as_ref().and_then(|c| c.diffuse)
                        }
                        _ => Some(wire),
                    };
                    if let Some(id) = resolved {
                        texs.push(id);
                        if let Some(target) = state
                            .textures
                            .get(&id)
                            .filter(|t| t.kind == TextureKind::Proxy)
                            .and_then(|t| t.target)
                        {
                            texs.push(target);
                        }
                    }
                    if let Some(id) =
                        pending_image(state, wire, &self.delivery, &self.kept, payloads)
                    {
                        pending |= !self.resident.get(&id).is_some_and(|r| bindable(r.kind))
                            && !(MODE == 2 && self.page_preview_gpu(state, wire).is_some());
                        texs.push(id);
                    }
                }
                let gpu = Some(wire)
                    .map(|t| match state.textures.get(&t) {
                        Some(e) if e.kind == TextureKind::Canvas => {
                            e.canvas.as_ref().and_then(|c| c.diffuse).unwrap_or(0)
                        }
                        _ => proxy_hop(state, t),
                    })
                    .inspect(|g| texs.push(*g))
                    .filter(|g| self.resident.get(g).is_some_and(|r| bindable(r.kind)))
                    .unwrap_or(WHITE_TEXTURE);
                let preview = if MODE == 2 { self.page_preview_gpu(state, wire) } else { None };
                let gpu = preview.unwrap_or_else(|| {
                    if MODE == 2 {
                        let resolved = loading_previews::image_id(state, wire);
                        resolved.filter(|g| self.resident.get(g).is_some_and(|r| bindable(r.kind))).unwrap_or(gpu)
                    } else { gpu }
                });
                let linear = preview.is_some() || s.linear.unwrap_or(true);
                let repeat = s.repeat.unwrap_or(false);
                SamplerUniform {
                    name: s.name.clone(),
                    texture: gpu,
                    sampler: (if linear { Sampler::LINEAR } else { 0 })
                        | if repeat {
                            Sampler::REPEAT
                        } else {
                            Sampler::CLAMP
                        },
                }
            })
            .collect();
        // P3-ST: the screen texture, which the module declares as SCREEN_TEXTURE.
        let mut samplers: Vec<SamplerUniform> = samplers;
        if info.screen.is_some() {
            samplers.push(SamplerUniform {
                name: "SCREEN_TEXTURE".into(),
                texture: SCREEN_TEXTURE,
                sampler: 0,
            });
        }
        let post_modulate = if info.light == LightMode::Unshaded {
            WHITE
        } else {
            canvas_modulate(state, key.canvas, self.sabotage.ignore_canvas_modulate)
        };
        // P3-VX: a program with its own vertex stage applies MODEL_MATRIX and CANVAS_MATRIX
        // apart, as GLES3 does (`model = canvas⁻¹ · final_transform`). A binding is per canvas
        // (`BindingKey::canvas`), so it carries the canvas transform the walk composes
        // (`viewport.global_xform · canvas.xform`) and Godot's float32 `affine_inverse` of it.
        let mut uniforms: Vec<Uniform> = uniforms;
        if info.vertex {
            let canvas_xf = self
                .canvas_xform(state, key.canvas)
                .unwrap_or(self.viewport.global_xform);
            uniforms.push(Uniform {
                name: "gsw_canvas_matrix".into(),
                value: UniformValue::Float(geom::to_mat4(&canvas_xf).to_vec()),
            });
            uniforms.push(Uniform {
                name: "gsw_canvas_inverse".into(),
                value: UniformValue::Float(
                    geom::to_mat4(&geom::affine_inverse(&canvas_xf)).to_vec(),
                ),
            });
        }
        texs.sort_unstable();
        texs.dedup();
        (
            Binding {
                program: info.program,
                post_modulate,
                uniforms,
                samplers,
            },
            texs,
            pending,
        )
    }

    /// Pushes `children` that the state holds, in draw order, onto `stack` with their items and
    /// returns their range: as listed when their `draw_index`es already increase strictly (the
    /// common case), else stably sorted by `draw_index` (ties keep list order, typed).
    fn children_into<'s>(
        &mut self,
        state: &'s ResolvedState,
        held: &'s overrides::FrozenWalk,
        parent: crate::state::Parent,
        children: &[Id],
        stack: &mut Vec<(Id, &'s Item)>,
    ) -> (usize, usize) {
        let from = stack.len();
        let mut last = i64::MIN;
        let mut in_order = true;
        let extra = held.children(parent);
        for c in children
            .iter()
            .chain(extra.iter().filter(|c| !children.contains(c)))
        {
            match state.items.get(c).or_else(|| held.items.get(c)) {
                Some(it) => {
                    if it.draw_index > last {
                        last = it.draw_index;
                    } else {
                        in_order = false;
                    }
                    stack.push((*c, it));
                }
                None => in_order = false,
            }
        }
        if !in_order {
            let order = &mut stack[from..];
            order.sort_by_key(|(_, it)| it.draw_index);
            if order
                .windows(2)
                .any(|w| w[0].1.draw_index == w[1].1.draw_index)
            {
                self.note(ApplyShortcut::TieAppendOrder.as_str(), 1);
            }
        }
        (from, stack.len())
    }

    /// One pose fold for both recursive cull and the cached root's ancestor-chain check.
    fn cull_pose(
        &self,
        id: Id,
        it: &Item,
        parent_xf: &Xform,
        parent_modulate: [f32; 4],
        cv: &WalkCanvas,
        ov: bool,
    ) -> Option<CullPose> {
        if !it.visible || it.visibility_layer & self.viewport.cull_mask == 0 {
            return None;
        }
        #[allow(unused_mut)]
        let mut modulate = mul4(self.display_local(id, it).modulate, parent_modulate);
        #[allow(unused_mut)]
        let mut final_xf = geom::mul(parent_xf, &self.display_local(id, it).xform);
        let mut own_xf: Option<Xform> = None;
        let mut raise = false;
        // TAG2 (§3.2): `final_xf' = O · (parent_xf · it.xform)`; children, cull and clips follow.
        if ov {
            if let Some(o) = self.overrides.get(&id) {
                if !o.visible {
                    return None;
                }
                raise = o.raise;
                modulate = mul4(modulate, o.modulate);
                if self.ov_sabotage.no_inherit {
                    own_xf = Some(geom::mul(&o.xform, &final_xf));
                } else {
                    final_xf = geom::mul(&o.xform, &final_xf);
                }
            }
        }
        if modulate[3] < 0.007 {
            return None;
        }
        // UIT (renderer_canvas_cull.cpp:330-333, :257, :373-377): the children always get the
        // composed transform; the item itself draws (and clips and culls) with the canvas's alone.
        let draw_xf = if it.use_identity_transform && !self.sabotage.ignore_identity_transform {
            cv.xform
        } else {
            own_xf.unwrap_or(final_xf)
        };
        Some(CullPose {
            final_xf,
            draw_xf,
            modulate,
            raise,
        })
    }

    #[allow(clippy::too_many_arguments)]
    fn cull_clip(
        &self,
        id: Id,
        it: &Item,
        clip: Option<Rect>,
        draw_xf: Xform,
        content_rect: Rect,
        clip_eff: bool,
        ov: bool,
    ) -> Option<Option<Rect>> {
        let mut own_clip = clip;
        let clips = if self.sabotage.ignore_clip {
            false
        } else if self.sabotage.clip_before_clear {
            clip_eff
        } else {
            it.clip
        };
        if clips {
            let rect = if it.custom_rect {
                it.custom_rect_rect
            } else {
                content_rect
            };
            let global = geom::xform_rect(&draw_xf, &rect);
            let global = if ov {
                self.overrides.get(&id).map_or(global, |o| o.outset_clip(global))
            } else {
                global
            };
            let vp = [
                0.0,
                0.0,
                self.viewport.width as f32,
                self.viewport.height as f32,
            ];
            let fc = geom::intersect(&clip.unwrap_or(vp), &global);
            if fc[2] < 0.5 || fc[3] < 0.5 {
                return None;
            }
            own_clip = Some([
                geom::round_half_away(fc[0]),
                geom::round_half_away(fc[1]),
                geom::round_half_away(fc[2]),
                geom::round_half_away(fc[3]),
            ]);
        }
        Some(own_clip)
    }

    fn cull_material_owner(
        id: Id,
        it: &Item,
        inherited: Option<(Id, Option<Id>)>,
    ) -> (Id, Option<Id>) {
        match inherited {
            Some(owner) if it.use_parent_material => owner,
            _ => (id, it.material),
        }
    }

    fn cull_group(&self, id: Id, it: &Item, held: bool) -> (Option<CanvasGroup>, bool, bool) {
        let group = if self.sabotage.drop_canvas_group {
            None
        } else {
            it.canvas_group
        };
        let has_commands = if held {
            self.items.get(&id).is_some_and(|r| r.has_commands)
        } else {
            !it.commands.list.is_empty()
        };
        let use_group = group.is_some_and(|g| g.fit_empty || has_commands);
        (group, has_commands, use_group)
    }

    #[allow(clippy::too_many_arguments)]
    fn static_environment(
        &self,
        state: &ResolvedState,
        it: &Item,
        parent_xf: &Xform,
        clip: Option<Rect>,
        parent_modulate: [f32; 4],
        z: i64,
        material_owner: Option<(Id, Option<Id>)>,
        cv: &WalkCanvas,
        ov: bool,
        enclosing_group: bool,
        raised: bool,
    ) -> static_cache::InheritedEnvironment {
        static_cache::InheritedEnvironment {
            parent_xform: parent_xf.map(f32::to_bits),
            parent_modulate: parent_modulate.map(f32::to_bits),
            parent_z: z,
            raised,
            z_relative: it.z_relative,
            material_owner,
            clip: clip.map(|r| r.map(f32::to_bits)),
            filter: self.default_filter(state),
            repeat: self.default_repeat(state),
            visibility_layer: it.visibility_layer,
            cull_mask: self.viewport.cull_mask,
            canvas: cv.id,
            layer: cv.layer,
            sublayer: cv.sublayer,
            canvas_xform: cv.xform.map(f32::to_bits),
            canvas_modulate: cv.modulate.map(f32::to_bits),
            overrides: ov,
            enclosing_group,
        }
    }

    #[allow(clippy::too_many_arguments)]
    fn cull<'s>(
        &mut self,
        state: &'s ResolvedState,
        held: &'s overrides::FrozenWalk,
        id: Id,
        it: &Item,
        parent_xf: &Xform,
        clip: Option<Rect>,
        parent_modulate: [f32; 4],
        z: i64,
        material_owner: Option<(Id, Option<Id>)>,
        cv: &WalkCanvas,
        stack: &mut Vec<(Id, &'s Item)>,
        ov: bool,
        enclosing_group: bool,
        raised: bool,
    ) {
        let Some(CullPose {
            final_xf,
            draw_xf,
            modulate,
            raise,
        }) = self.cull_pose(id, it, parent_xf, parent_modulate, cv, ov)
        else {
            return;
        };
        let raised = raised || raise;
        // A hidden root reserves neither a quad nor attach order; retain its bake for show.
        let static_active = !self.static_cache.is_empty();
        if static_active && self.static_cache.stats(id).is_some() {
            let environment = self.static_environment(
                state,
                it,
                parent_xf,
                clip,
                parent_modulate,
                z,
                material_owner,
                cv,
                ov,
                enclosing_group,
                raised,
            );
            if self.attach_static(id, environment) {
                return;
            }
        }
        // G7o3: what the walk reads of the item's record, in one lookup (the walk changes no
        // lowering).
        let (content_rect, draws_something, clip_eff) = match self.items.get(&id) {
            Some(r) => (r.lowered.rect, !r.lowered.draws.is_empty(), r.clip_eff),
            None => ([0.0; 4], false, false),
        };
        let Some(own_clip) = self.cull_clip(id, it, clip, draw_xf, content_rect, clip_eff, ov)
        else {
            return;
        };
        let z = absolute_z(z, it);
        let attach_z = (raised, z as i32);
        // The material owner and its material (the owner is this item or a walked ancestor).
        let owner = Self::cull_material_owner(id, it, material_owner);
        let eff = self.material_of(state, owner.1);
        let MaterialEff {
            blend,
            unshaded,
            light_only,
            skip,
            ..
        } = eff;
        let canvas = cv.id;
        // CG3 (renderer_canvas_cull.cpp:458-478): an item with a canvas group and commands (or
        // `fit_empty`) culls every child, behind or not, before it attaches, and its range is
        // what they attached at its z and in its draw-order band since it began.
        let (group, has_commands, use_group) =
            self.cull_group(id, it, held.items.contains_key(&id));
        let child_enclosing_group =
            static_active && (enclosing_group || use_group || it.copy_to_backbuffer.is_some());
        let group_from = self.attach.len();
        let (from, to) = self.children_into(
            state,
            held,
            crate::state::Parent {
                kind: crate::state::ParentKind::Item,
                id,
            },
            &it.children,
            stack,
        );
        for k in from..to {
            let (c, ci) = stack[k];
            if ci.behind || use_group {
                self.cull(
                    state,
                    held,
                    c,
                    ci,
                    &final_xf,
                    own_clip,
                    modulate,
                    z,
                    Some(owner),
                    cv,
                    stack,
                    ov,
                    child_enclosing_group,
                    raised,
                );
            }
        }
        // CG3: the item's global rect (`_cull_canvas_item`'s `global_rect`), and for a group owner
        // with a range Godot's adjustments in `_attach_canvas_item_for_draw` (:185-240): the range's
        // rects merged, a `fit_empty` owner without commands drawing that union grown by
        // `fit_margin` (a rect synthesized in its local space), and the owner's rect grown by
        // `clear_margin`.
        let own_rect = if it.custom_rect {
            it.custom_rect_rect
        } else {
            content_rect
        };
        let mut global_rect = geom::xform_rect(&draw_xf, &own_rect);
        let mut synth_rect: Option<Rect> = None;
        let mut ranged = false;
        if let (true, Some(g)) = (use_group, group) {
            let mut first: Option<usize> = None;
            let mut accum: Rect = [0.0; 4];
            for k in group_from..self.attach.len() {
                let a = &self.attach[k];
                if a.z != attach_z {
                    continue;
                }
                accum = match first {
                    None => a.global_rect,
                    Some(_) => geom::merge(&accum, &a.global_rect),
                };
                first.get_or_insert(k);
            }
            if let Some(k) = first {
                ranged = true;
                if g.fit_empty && !has_commands {
                    if accum == [0.0; 4] {
                        accum = [0.0, 0.0, 1.0, 1.0];
                    }
                    let fitted = grow(accum, g.fit_margin);
                    synth_rect = Some(geom::xform_rect(&geom::affine_inverse(&final_xf), &fitted));
                    global_rect = grow(fitted, g.clear_margin);
                } else {
                    global_rect = grow(geom::merge(&global_rect, &accum), g.clear_margin);
                }
                self.attach[k].group_start = Some(id);
                self.groups.insert(
                    id,
                    GroupInfo {
                        group: g,
                        global_rect,
                        synth: synth_rect.is_some(),
                    },
                );
            }
        }
        // CG3: an owner drawn through Godot's default group shader is `unshaded` (its row carries
        // no canvas modulate); a clip-and-draw owner's plain pass in the back buffer is shaded.
        let group_unshaded = ranged
            && owner.1.is_none()
            && group.is_some_and(|g| g.mode != CanvasGroupMode::ClipAndDraw);
        // An item-space program takes the canvas modulate after its code (the binding's
        // `post_modulate`), so its row carries none.
        let program = match eff.program {
            Some((material, hash)) if (draws_something || synth_rect.is_some()) && !light_only => {
                let instanced = matches!(
                    self.programs.get(&hash),
                    Some(ProgramEntry::Ready(info)) if info.has_instance_uniforms()
                );
                1 + self.binding_slot(BindingKey {
                    material,
                    canvas,
                    item: instanced.then_some(id),
                    hash,
                })
            }
            _ => 0,
        };
        if let Some(rec) = self.items.get_mut(&id) {
            rec.walked = self.walk_serial;
            rec.scissor = own_clip;
            rec.final_xform = final_xf;
            rec.draw_xform = draw_xf;
            rec.child_modulate = modulate;
            rec.canvas = canvas;
            rec.unshaded = unshaded;
            rec.program_bound = eff.program.is_some();
            rec.screen = eff.screen;
            rec.canvas_modulate = if unshaded || rec.program_bound || group_unshaded {
                WHITE
            } else {
                cv.modulate
            };
            // _attach_canvas_item_for_draw: an item is drawn only when its global rect (the custom
            // rect, else its content's; CG3: a group owner's adjusted one) touches the viewport
            // rect, borders included (renderer_canvas_cull.cpp:247; gate 3's `cull` region).
            let vp = [
                0.0,
                0.0,
                self.viewport.width as f32,
                self.viewport.height as f32,
            ];
            rec.on_screen = geom::intersects_inclusive(&vp, &global_rect);
            // The item's row (write_row's), now that its walk results are set.
            let row = Row {
                xform: rec.draw_xform,
                modulate: mul4(
                    mul4(rec.child_modulate,
                        self.tweens
                            .display
                            .get(&id)
                            .filter(|_| {
                                !(self.ov_sabotage.frozen_still_applies
                                    && self.frozen.contains_key(&id))
                            })
                            .map_or(it.self_modulate, |d| d.self_modulate),
                    ),
                    rec.canvas_modulate,
                ),
                flags: row_flags(&rec.lowered),
                reserved: 0,
            };
            let r = rec.row;
            if self.list.items[r as usize] != row {
                self.list.items[r as usize] = row;
                self.list.dirty.items.add(r, r + 1);
                self.stats.rows_written += 1;
            }
            let row_index = rec.row;
            let would_emit =
                (!rec.lowered.draws.is_empty() || synth_rect.is_some()) && !light_only && !skip;
            let emit = would_emit && rec.on_screen;
            // CG3: a `copy_to_backbuffer` item is attached for its copy whatever it draws
            // (renderer_canvas_cull.cpp:247), and a group owner whenever its range is on screen
            // (its group must close).
            let copy = it.copy_to_backbuffer.map(|r| {
                if self.sabotage.full_backbuffer_copy {
                    [0.0; 4]
                } else {
                    r
                }
            });
            // PH2: parked (see `Attach::parked`); with parking on there is no group or copy.
            let parked = self.parking && would_emit && !rec.on_screen;
            if emit || parked || copy.is_some() || (ranged && rec.on_screen) {
                let scissor =
                    own_clip.map(|r| [r[0] as i32, r[1] as i32, r[2] as i32, r[3] as i32]);
                let order = self.attach.len() as u32 + self.static_render.order_offset;
                if let Some(local) = synth_rect {
                    self.write_group_quad(id, row_index, local);
                }
                self.attach.push(Attach {
                    order,
                    global_rect,
                    group_start: None,
                    canvas_group: group,
                    copy,
                    has_material: owner.1.is_some(),
                    emit,
                    synth: synth_rect.is_some(),
                    would_emit,
                    parked,
                    item: id,
                    z: attach_z,
                    scissor,
                    blend,
                    program,
                    filter: if it.texture_filter == Filter::Default {
                        self.default_filter(state)
                    } else {
                        it.texture_filter
                    },
                    repeat: if it.texture_repeat == Repeat::Default {
                        self.default_repeat(state)
                    } else {
                        it.texture_repeat
                    },
                });
            }
        }
        for k in from..to {
            let (c, ci) = stack[k];
            if !ci.behind && !use_group {
                self.cull(
                    state,
                    held,
                    c,
                    ci,
                    &final_xf,
                    own_clip,
                    modulate,
                    z,
                    Some(owner),
                    cv,
                    stack,
                    ov,
                    child_enclosing_group,
                    raised,
                );
            }
        }
        stack.truncate(from);
    }

    /// The effective material's blend, and whether it is unshaded or light-only (
    /// no lights reach the wire, so `normal` draws unlit and `light_only` draws nothing).
    fn material_of(&mut self, state: &ResolvedState, material: Option<Id>) -> MaterialEff {
        let mut eff = self.material_unswapped(state, material);
        if self.sabotage.blend_swap {
            eff.blend = match eff.blend {
                Blend::Add => Blend::Sub,
                Blend::Sub => Blend::Add,
                other => other,
            };
        }
        eff
    }

    /// `material`: the material owner's material.
    fn material_unswapped(&mut self, state: &ResolvedState, material: Option<Id>) -> MaterialEff {
        let (eff, note) = resolve_material(
            state, material, &self.sabotage, &self.programs, &self.deferred, &self.linking,
        );
        if let Some(note) = note {
            self.note(note.as_str(), 1);
        }
        eff
    }

    /// PM3: fill every instanced draw's range from its multimesh's newest buffer, where the
    /// buffer moved since the range was last written (every range after an assembly), and mark
    /// the instances that changed. Per instance: the transform rows (preceded by the item's draw
    /// transform when one is set), the colour (white without colours) and the custom data (zero
    /// without), the last two through GLES3's half floats when [`Applier::half_instances`].
    fn write_instances(&mut self, state: &ResolvedState, payloads: &PayloadStore) {
        let half = self.half_instances;
        for slot in &mut self.mm_slots {
            // PM6b: an emitter's simulated buffer is the 2D layout with colours and custom data.
            let (floats, serial, stride, colors, custom) = if slot.particles {
                let Some(buf) = payloads.particles.get(slot.multimesh) else {
                    continue;
                };
                let n = particles::PT_INSTANCE_FLOATS;
                (&buf.floats[..], buf.serial, n, true, true)
            } else {
                let (Some(buf), Some(m)) = (
                    payloads.multimeshes.get(slot.multimesh),
                    state.multimeshes.get(&slot.multimesh),
                ) else {
                    continue;
                };
                (&buf.floats[..], buf.serial, m.stride() as usize, m.colors, m.custom)
            };
            if serial == slot.written {
                continue;
            }
            let (first, count) = (slot.first as usize, slot.count as usize);
            if floats.len() < count * stride || self.list.instances.len() < first + count {
                continue;
            }
            slot.written = serial;
            let round = |c: [f32; 4]| if half { geom::godot_half4(c) } else { c };
            let mut changed: Option<(u32, u32)> = None;
            for i in 0..count {
                let d = &floats[i * stride..(i + 1) * stride];
                let xform = match &slot.draw_xform {
                    None => [d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7]],
                    Some(t) => {
                        // draw × instance, as columns: x = (d0, d4), y = (d1, d5), o = (d3, d7).
                        let x = [t[0] * d[0] + t[2] * d[4], t[1] * d[0] + t[3] * d[4]];
                        let y = [t[0] * d[1] + t[2] * d[5], t[1] * d[1] + t[3] * d[5]];
                        let o = [
                            t[0] * d[3] + t[2] * d[7] + t[4],
                            t[1] * d[3] + t[3] * d[7] + t[5],
                        ];
                        [x[0], y[0], 0.0, o[0], x[1], y[1], 0.0, o[1]]
                    }
                };
                let mut at = 8;
                let color = if colors {
                    at += 4;
                    round([d[8], d[9], d[10], d[11]])
                } else {
                    [1.0; 4]
                };
                let custom = if custom {
                    round([d[at], d[at + 1], d[at + 2], d[at + 3]])
                } else {
                    [0.0; 4]
                };
                let inst = Instance {
                    xform,
                    color,
                    custom,
                };
                let k = first + i;
                if self.list.instances[k] != inst {
                    self.list.instances[k] = inst;
                    changed = Some(match changed {
                        Some((a, _)) => (a, k as u32 + 1),
                        None => (k as u32, k as u32 + 1),
                    });
                }
            }
            self.instances_written += count as u64;
            if let Some((a, b)) = changed {
                self.list.dirty.instances.add(a, b);
            }
        }
    }

    /// CG3: the four vertices of `id`'s synthesized group rect (`local`, in its item space): a
    /// white `TYPE_RECT` as the lowering writes one (`lower::Builder::quad`, src `(0, 0, 1, 1)`),
    /// allocated at the slab's end on first use and marked dirty only when they change.
    fn write_group_quad(&mut self, id: Id, row: u32, local: Rect) {
        let start = match self.group_quads.get(&id) {
            Some(&v) => v,
            None => {
                let v = self.list.vertices.len() as u32;
                self.list
                    .vertices
                    .extend_from_slice(&[Vertex::default(); 4]);
                self.group_quads.insert(id, v);
                v
            }
        };
        let base = [[0.0f32, 0.0], [0.0, 1.0], [1.0, 1.0], [1.0, 0.0]];
        let [x, y, w, h] = local;
        let mut quad = [Vertex::default(); 4];
        for (v, b) in quad.iter_mut().zip(base) {
            *v = Vertex {
                pos: [x + w.abs() * b[0], y + h.abs() * b[1]],
                uv: b,
                color: WHITE,
                item: row,
            };
        }
        let at = start as usize;
        if self.list.vertices[at..at + 4] != quad {
            self.list.vertices[at..at + 4].copy_from_slice(&quad);
            self.list.dirty.vertices.add(start, start + 4);
        }
    }

    fn write_row(&mut self, state: &ResolvedState, id: Id) {
        let Some(rec) = self.items.get(&id) else {
            return;
        };
        if rec.walked != self.walk_serial {
            return;
        }
        let Some(it) = state.items.get(&id) else {
            return;
        };
        let modulate = mul4(
            mul4(rec.child_modulate,
                self.tweens
                    .display
                    .get(&id)
                    .filter(|_| {
                        !(self.ov_sabotage.frozen_still_applies && self.frozen.contains_key(&id))
                    })
                    .map_or(it.self_modulate, |d| d.self_modulate),
            ),
            rec.canvas_modulate,
        );
        let row = Row {
            xform: rec.draw_xform,
            modulate,
            flags: row_flags(&rec.lowered),
            reserved: 0,
        };
        let r = rec.row;
        if self.list.items[r as usize] != row {
            self.list.items[r as usize] = row;
            self.list.dirty.items.add(r, r + 1);
            self.stats.rows_written += 1;
        }
    }

    // ------------------------------------------------------------------------------- assembly

    fn assemble(&mut self, state: &ResolvedState) {
        match self.loading_placeholder {
            LoadingPlaceholder::White => self.assemble_with::<0>(state),
            LoadingPlaceholder::None => self.assemble_with::<1>(state),
            LoadingPlaceholder::Preview => self.assemble_with::<2>(state),
        }
    }

    // White has the standard assembly loop, without a pending-slot lookup per draw.
    fn assemble_with<const MODE: u8>(&mut self, state: &ResolvedState) {
        if MODE != 0 {
            debug_assert!(
                self.binding_pending.len() == self.binding_keys.len()
                    && self.binding_keys.iter().enumerate().all(|(slot, key)| {
                        key.is_none_or(|key| {
                            self.binding_inputs
                                .get(slot)
                                .and_then(Option::as_ref)
                                .is_some_and(|(cached, _)| *cached == key)
                        })
                    }),
                "pending sampler bindings must be refreshed before assembly"
            );
        }
        if self.census_text {
            lower::classify_census_text(state, self.items.values_mut().map(|r| &mut r.lowered));
        }
        // The table the cover walk culled is rebuilt from the assembled one.
        self.cover_unswap();
        // G7o2: the previous index buffer and draw table, to mark only what changed.
        let old_indices = std::mem::take(&mut self.list.indices);
        let old_draws = std::mem::take(&mut self.list.draws);
        self.list.indices = std::mem::take(&mut self.spare_indices);
        self.list.draws = std::mem::take(&mut self.spare_draws);
        self.list.indices.clear();
        self.list.draws.clear();
        self.list.instanced.clear();
        self.mm_slots.clear();
        let mut instances = 0u32;
        let mut lowered_draws = 0u32;
        let mut skips = 0u32;
        let mut attached = 0u32;
        // G7o3: the last wire texture's table facts (consecutive draws mostly share one): its
        // canvas-texture diffuse, filter and repeat, and whether what it draws is resident.
        // render-stream/16: and the texture the draw binds (a proxy's target, one hop).
        type TexFacts = (Option<(Id, Filter, Repeat)>, bool, Id);
        let mut memo: Option<(Id, TexFacts)> = None;
        // P3-ST, CG3: GLES3's per-item back-buffer bookkeeping (`canvas_render_items`,
        // rasterizer_canvas_gles3.cpp:409-540), reset per canvas (one call each), first as a list
        // of emissions (which attach entry draws, how) with the back-buffer operations before
        // each, then as draws.
        let static_active = !self.static_cache.is_empty();
        if static_active {
            self.static_render.draw_owners.clear();
            self.static_render.uses.clear();
            self.static_render.op_before.clear();
            self.static_render.op_owners.clear();
        }
        let (vw, vh) = (self.viewport.width, self.viewport.height);
        let whole = [0, 0, vw as i32, vh as i32];
        let mut emits = std::mem::take(&mut self.spare_emits);
        let mut ops = std::mem::take(&mut self.spare_ops);
        emits.clear();
        ops.clear();
        self.list.screen_ops.clear();
        // CG3: each group owner's attach entry (a clip-and-draw owner draws first in its group).
        let mut owner_at: IdMap<u32> = IdMap::default();
        if !self.groups.is_empty() {
            for (i, a) in self.attach.iter().enumerate() {
                if self.groups.contains_key(&a.item) {
                    owner_at.insert(a.item, i as u32);
                }
            }
        }
        {
            let mut cached_source = None;
            let mut group_source = None;
            let mut canvas: Option<Id> = None;
            let mut open: Option<Id> = None;
            let (mut backbuffer_copy, mut gen_mipmaps) = (false, false);
            let (mut cached, mut mips_cached) = (false, false);
            // `back_buffer_rect`: `None` is `Rect2()`, the whole target.
            let mut bb_rect: Option<[i32; 4]> = None;
            let op = |kind, region: [i32; 4], mipmaps, sample_mips| ScreenOp {
                before: 0,
                kind,
                region,
                mipmaps,
                sample_mips,
            };
            for (i, a) in self.attach.iter().enumerate() {
                if a.parked {
                    continue;
                }
                let Some(rec) = self.items.get(&a.item) else {
                    continue;
                };
                if canvas != Some(rec.canvas) {
                    canvas = Some(rec.canvas);
                    open = None;
                    (backbuffer_copy, gen_mipmaps, cached, mips_cached) =
                        (false, false, false, false);
                    bb_rect = None;
                    cached_source = None;
                    group_source = None;
                }
                let ops_from = ops.len() as u32;
                // A BackBufferCopy outside any group (its rect untransformed; `Rect2()` is whole).
                if let (Some(c), None) = (a.copy, open) {
                    backbuffer_copy = true;
                    bb_rect = Some(back_buffer_region(&c, vw, vh));
                }
                // A screen reader outside any group: a copy unless one was taken in this canvas.
                if let (true, Some(mips), None) = (a.program != BUILTIN_PROGRAM, rec.screen, open) {
                    if !cached || self.sabotage.screen_copy_per_reader {
                        backbuffer_copy = true;
                        bb_rect = None;
                        gen_mipmaps = mips;
                    } else if !mips_cached {
                        gen_mipmaps = mips;
                    }
                }
                // The first entry of a group's range opens it (an inner owner's is ignored while
                // one is open): a clip group copies its rect (a clip-and-draw owner then draws
                // plainly into it), a transparent one clears the back buffer.
                let mut pre_owner: Option<u32> = None;
                let mut opens_group = false;
                if let (Some(owner), None) = (a.group_start, open) {
                    if let Some(g) = self.groups.get(&owner) {
                        if g.group.mode == CanvasGroupMode::Transparent {
                            ops.push(op(ScreenOpKind::Clear, whole, false, mips_cached));
                        } else {
                            let region = back_buffer_region(&g.global_rect, vw, vh);
                            ops.push(op(ScreenOpKind::Copy, region, false, mips_cached));
                            if g.group.mode == CanvasGroupMode::ClipAndDraw {
                                pre_owner = owner_at.get(&owner).copied();
                            }
                        }
                        backbuffer_copy = false;
                        open = Some(owner);
                        opens_group = true;
                        group_source = Some(ops.len() - 1);
                    }
                }
                if let Some(at) = pre_owner {
                    emits.push(Emit {
                        at,
                        ops: (ops_from, ops.len() as u32),
                        flags: DRAW_TO_BACK_BUFFER,
                        group: 0,
                        pre: true,
                        opens_group: true,
                        closes_group: false,
                    });
                }
                let ops_mid = ops.len() as u32;
                // An item with group state reached with no group open draws nothing, unless it
                // is clip-and-draw (which then draws plainly).
                let skip = open.is_none()
                    && a.canvas_group
                        .is_some_and(|g| g.mode != CanvasGroupMode::ClipAndDraw);
                // The owner closes its group and draws through its group program.
                let mut group = 0u32;
                let closes_group = open == Some(a.item);
                if closes_group {
                    if let Some(g) = self.groups.get(&a.item) {
                        if g.group.blur_mipmaps {
                            let region = back_buffer_region(&g.global_rect, vw, vh);
                            ops.push(op(ScreenOpKind::Mipmaps, region, false, mips_cached));
                        }
                        group = match g.group.mode {
                            CanvasGroupMode::ClipAndDraw => DRAW_GROUP_CLIP,
                            _ if a.has_material => 0,
                            CanvasGroupMode::ClipOnly => DRAW_GROUP_CLIP,
                            CanvasGroupMode::Transparent => DRAW_GROUP_COMPOSITE,
                        };
                    }
                    open = None;
                }
                if backbuffer_copy {
                    let region = bb_rect.unwrap_or(whole);
                    ops.push(op(ScreenOpKind::Copy, region, gen_mipmaps, gen_mipmaps));
                    backbuffer_copy = false;
                    cached = true;
                    cached_source = Some(ops.len() - 1);
                    mips_cached = gen_mipmaps;
                    gen_mipmaps = false;
                }
                if static_active && gen_mipmaps {
                    if let Some(source) = cached_source {
                        self.static_render.uses.push((a.item, source));
                    }
                }
                if gen_mipmaps {
                    let region = bb_rect.unwrap_or(whole);
                    ops.push(op(ScreenOpKind::Mipmaps, region, false, true));
                    gen_mipmaps = false;
                    mips_cached = true;
                }
                if static_active && a.emit && !skip {
                    let source = if closes_group || open.is_some() {
                        group_source
                    } else if a.program != BUILTIN_PROGRAM && rec.screen.is_some() {
                        cached_source
                    } else {
                        None
                    };
                    if let Some(source) = source {
                        self.static_render.uses.push((a.item, source));
                    }
                }
                if closes_group {
                    group_source = None;
                }
                let to_back_buffer = if open.is_some() {
                    DRAW_TO_BACK_BUFFER
                } else {
                    0
                };
                emits.push(Emit {
                    at: if skip || !a.emit { u32::MAX } else { i as u32 },
                    ops: (
                        if pre_owner.is_some() {
                            ops_mid
                        } else {
                            ops_from
                        },
                        ops.len() as u32,
                    ),
                    flags: to_back_buffer | group,
                    group,
                    pre: false,
                    opens_group: opens_group && pre_owner.is_none(),
                    closes_group,
                });
                if a.synth {
                    if let Some(bake) = self.static_render.bakes.get(&a.item) {
                        let from = ops.len() as u32;
                        for &o in &bake.tail_ops {
                            ops.push(o);
                            match o.kind {
                                ScreenOpKind::Copy => {
                                    cached = true;
                                    mips_cached = o.mipmaps;
                                    bb_rect = Some(o.region);
                                    cached_source = Some(ops.len() - 1);
                                }
                                ScreenOpKind::Mipmaps => {
                                    mips_cached = true;
                                }
                                ScreenOpKind::Clear => {}
                            }
                        }
                        emits.push(Emit {
                            at: u32::MAX,
                            ops: (from, ops.len() as u32),
                            flags: 0,
                            group: 0,
                            pre: false,
                            opens_group: false,
                            closes_group: false,
                        });
                    }
                }
                if static_active {
                    self.static_render.op_owners.resize(ops.len(), a.item);
                }
            }
        }
        // The draws, each operation run before the next non-empty draw.
        if static_active {
            self.static_render.op_before.resize(ops.len(), None);
        }
        let mut pending_sources: Vec<usize> = Vec::new();
        let mut pending: Vec<ScreenOp> = Vec::new();
        let mut emit_starts = if self.groups.is_empty() {
            Vec::new()
        } else {
            Vec::with_capacity(emits.len() + 1)
        };
        for e in &emits {
            if !self.groups.is_empty() {
                emit_starts.push(self.list.draws.len());
            }
            pending.extend_from_slice(&ops[e.ops.0 as usize..e.ops.1 as usize]);
            if static_active {
                pending_sources.extend(e.ops.0 as usize..e.ops.1 as usize);
            }
            if e.at == u32::MAX {
                continue;
            }
            let a = &self.attach[e.at as usize];
            // Every attached item has its record (and so its state entry: a removal re-walks).
            let Some(rec) = self.items.get(&a.item) else {
                continue;
            };
            if !e.pre {
                attached += 1;
            }
            // A group program is Godot's default material: builtin, mix.
            let (program, blend) = if e.group != 0 {
                (BUILTIN_PROGRAM, Blend::Mix)
            } else {
                (a.program, a.blend)
            };
            if MODE != 0
                && program != BUILTIN_PROGRAM
                && self
                    .binding_pending
                    .get((program - 1) as usize)
                    .copied()
                    .unwrap_or(false)
            {
                skips += rec.lowered.draws.len() as u32;
                continue;
            }
            let extra = e.flags;
            let (item_filter, item_repeat) = (a.filter, a.repeat);
            // G7o4: an untextured item's draws through the builtin program ignore the texture.
            let untextured = if program == BUILTIN_PROGRAM && row_flags(&rec.lowered) != 0 {
                DRAW_UNTEXTURED
            } else {
                0
            };
            let mut push = |list: &mut DrawList, draw: Draw| {
                let mut draw = draw;
                if !pending.is_empty() && draw.index_count > 0 {
                    draw.flags |= DRAW_SCREEN_OPS;
                    let before = list.draws.len() as u32;
                    if static_active {
                        for source in pending_sources.drain(..) {
                            self.static_render.op_before[source] = Some(before as usize);
                        }
                    }
                    for mut o in pending.drain(..) {
                        o.before = before;
                        list.screen_ops.push(o);
                    }
                }
                if static_active {
                    self.static_render.draw_owners.push(a.item);
                }
                list.draws.push(draw);
            };
            if a.synth {
                if let Some(bake) = self.static_render.bakes.get(&a.item) {
                    let first = self.list.indices.len() as u32;
                    self.list
                        .indices
                        .extend([0, 2, 1, 3, 2, 0].iter().map(|i| bake.vstart + i));
                    push(
                        &mut self.list,
                        Draw {
                            first_index: first,
                            index_count: 6,
                            texture: bake.texture,
                            sampler: Sampler::CLAMP,
                            blend: Blend::Disabled as u32,
                            program: BUILTIN_PROGRAM,
                            ..Draw::default()
                        },
                    );
                    continue;
                }
                // CG3: the owner's synthesized `CANVAS_RECT_IS_GROUP` rect (white, untextured).
                if let Some(&base) = self.group_quads.get(&a.item) {
                    lowered_draws += 1;
                    let first = self.list.indices.len() as u32;
                    self.list
                        .indices
                        .extend([0, 2, 1, 3, 2, 0].iter().map(|i| base + i));
                    let scissor = a.scissor;
                    push(
                        &mut self.list,
                        Draw {
                            first_index: first,
                            index_count: 6,
                            texture: WHITE_TEXTURE,
                            sampler: sampler_bits(item_filter, item_repeat, false),
                            blend: blend as u32,
                            program,
                            scissor: scissor.unwrap_or([0; 4]),
                            flags: if scissor.is_some() { DRAW_SCISSOR } else { 0 } | extra,
                            msdf: [0.0; 2],
                        },
                    );
                }
                continue;
            }
            for ld in &rec.lowered.draws {
                lowered_draws += 1;
                let LDraw {
                    text,
                    first_index,
                    index_count,
                    tex,
                    force_repeat,
                    clip_ignored,
                    msdf,
                    instanced,
                } = *ld;
                let (texture, filter, repeat) = match tex {
                    TexRef::White => (WHITE_TEXTURE, item_filter, item_repeat),
                    TexRef::Wire(tid) | TexRef::Preview { wire: tid, .. } => {
                        let (canvas, drawable, gpu) = match memo {
                            Some((t, facts)) if t == tid => facts,
                            _ => {
                                let entry = state.textures.get(&tid);
                                let canvas = match entry {
                                    Some(t) if t.kind == TextureKind::Canvas => {
                                        let ct = t.canvas.as_ref();
                                        Some((
                                            ct.and_then(|c| c.diffuse).unwrap_or(0),
                                            ct.map_or(Filter::Default, |c| c.filter),
                                            ct.map_or(Repeat::Default, |c| c.repeat),
                                        ))
                                    }
                                    _ => None,
                                };
                                let gpu = match (canvas, entry) {
                                    (Some(c), _) => proxy_hop(state, c.0),
                                    (None, Some(t))
                                        if t.kind == TextureKind::Proxy
                                            && t.status == EntryStatus::Ok =>
                                    {
                                        t.target.unwrap_or(tid)
                                    }
                                    _ => tid,
                                };
                                let drawable =
                                    self.resident.get(&gpu).is_some_and(|r| bindable(r.kind));
                                memo = Some((tid, (canvas, drawable, gpu)));
                                (canvas, drawable, gpu)
                            }
                        };
                        // A canvas texture draws its diffuse with its own filter/repeat when set.
                        let preview = if MODE == 2 {
                            match tex {
                                TexRef::Preview { gpu, .. } => Some(gpu),
                                _ => loading_previews::page_gpu(state, &self.resident, &self.preview_gpu, tid),
                            }
                        } else { None };
                        let drawable = drawable || preview.is_some();
                        let gpu = preview.unwrap_or(gpu);
                        let (gpu, f, r) = match canvas {
                            Some((_, cf, cr)) => (
                                gpu,
                                if cf != Filter::Default {
                                    cf
                                } else {
                                    item_filter
                                },
                                if cr != Repeat::Default {
                                    cr
                                } else {
                                    item_repeat
                                },
                            ),
                            None => (gpu, item_filter, item_repeat),
                        };
                        if !drawable {
                            skips += 1;
                            continue;
                        }
                        (gpu, if preview.is_some() { Filter::Linear } else { f }, r)
                    }
                };
                let first = self.list.indices.len() as u32;
                let base = rec.vstart;
                self.list.indices.extend(
                    rec.lowered.idx[first_index as usize..(first_index + index_count) as usize]
                        .iter()
                        .map(|i| base + i),
                );
                let scissor = if clip_ignored { None } else { a.scissor };
                push(
                    &mut self.list,
                    Draw {
                        first_index: first,
                        index_count,
                        texture,
                        sampler: sampler_bits(filter, repeat, force_repeat),
                        blend: blend as u32,
                        program,
                        scissor: scissor.unwrap_or([0; 4]),
                        flags: if scissor.is_some() { DRAW_SCISSOR } else { 0 }
                            | if msdf.is_some() { DRAW_MSDF } else { 0 }
                            | if self.census_text && text == lower::TextKind::Glyph {
                                gsw_canvas_draw_list::DRAW_TEXT_GLYPH
                            } else {
                                0
                            }
                            | if instanced.is_some() {
                                DRAW_INSTANCED
                            } else {
                                0
                            }
                            | untextured
                            | extra,
                        msdf: msdf.unwrap_or([0.0; 2]),
                    },
                );
                // PM3: the draw's instance range; `write_instances` fills it after the assembly.
                if let Some(li) = instanced {
                    self.list.instanced.push(InstancedDraw {
                        draw: self.list.draws.len() as u32 - 1,
                        first: instances,
                        count: li.count,
                    });
                    self.mm_slots.push(MmSlot {
                        multimesh: li.multimesh,
                        particles: li.particles,
                        draw_xform: li.draw_xform,
                        first: instances,
                        count: li.count,
                        written: 0,
                    });
                    instances += li.count;
                }
            }
        }
        if !self.groups.is_empty() {
            emit_starts.push(self.list.draws.len());
        }
        self.cover.group_ranges.clear();
        let mut group_start = None;
        for (i, e) in emits.iter().enumerate().filter(|_| !self.groups.is_empty()) {
            if e.opens_group {
                group_start = Some(emit_starts[i]);
            }
            if e.closes_group {
                if let Some(first) = group_start.take() {
                    self.cover.group_ranges.push(gsw_canvas_draw_list::cover::groups::GroupRange {
                        first,
                        composite: emit_starts[i]..emit_starts[i + 1],
                    });
                }
            }
        }
        self.spare_emits = emits;
        self.spare_ops = ops;
        // PM3: stale contents past a moved slot are rewritten (and marked) by `write_instances`.
        self.list
            .instances
            .resize(instances as usize, Instance::default());
        if skips > 0 {
            self.note(ApplyShortcut::TextureNotResident.as_str(), u64::from(skips));
        }
        self.stats.lowered_draws = lowered_draws;
        self.stats.assembly_skips = skips;
        self.stats.attached_items = attached;
        // The changed span: from the first index that differs to the last one that does (to the
        // end when the length changed). Pending ranges of an unconsumed list are kept.
        let new = &self.list.indices;
        let n = new.len();
        let common = n.min(old_indices.len());
        let first = (0..common)
            .find(|&i| new[i] != old_indices[i])
            .unwrap_or(common);
        let end = if n == old_indices.len() {
            (first..n)
                .rev()
                .find(|&i| new[i] != old_indices[i])
                .map_or(first, |i| i + 1)
        } else {
            n
        };
        if first < end {
            self.list.dirty.indices.add(first as u32, end as u32);
        }
        if self.list.draws != old_draws {
            self.list.dirty.draws = true;
        }
        self.spare_indices = old_indices;
        self.spare_draws = old_draws;
    }

    /// G7o2: the dirty ranges sorted and merged across small gaps, so an executor uploads a few
    /// spans instead of one call per item (re-sending unchanged elements in a gap is harmless).
    fn coalesce_dirty(&mut self) {
        fn merge(r: &mut gsw_canvas_draw_list::Ranges, gap: u32) {
            if r.as_slice().len() < 2 {
                return;
            }
            let mut v = r.as_slice().to_vec();
            v.sort_unstable();
            r.clear();
            let mut cur = v[0];
            for &(a, b) in &v[1..] {
                if a <= cur.1.saturating_add(gap) {
                    cur.1 = cur.1.max(b);
                } else {
                    r.add(cur.0, cur.1);
                    cur = (a, b);
                }
            }
            r.add(cur.0, cur.1);
        }
        merge(&mut self.list.dirty.items, DIRTY_GAP_ROWS);
        merge(&mut self.list.dirty.vertices, DIRTY_GAP_VERTICES);
        merge(&mut self.list.dirty.indices, DIRTY_GAP_INDICES);
    }

    // ------------------------------------------------------------------------------- rows-only

    /// Recompute the rows of `id`'s subtree after a transform or modulate change. Returns false
    /// when the change needs the walk (a clipping item in the subtree, or the alpha cut flips).
    fn move_subtree(&mut self, state: &ResolvedState, id: Id) -> bool {
        let Some(it) = state.items.get(&id) else {
            return true;
        };
        let Some(rec) = self.items.get(&id) else {
            return true;
        };
        if rec.walked != self.walk_serial {
            // Not drawn now; the change matters only once it becomes visible (structural then).
            return true;
        }
        let (parent_xf, parent_mod) = match it.parent {
            Some(p) if p.kind == crate::state::ParentKind::Item => match self.items.get(&p.id) {
                Some(pr) if pr.walked == self.walk_serial => (pr.final_xform, pr.child_modulate),
                _ => return true,
            },
            Some(p) => match self.canvas_xform(state, p.id) {
                Some(xf) => (xf, WHITE),
                None => return true,
            },
            None => return true,
        };
        // TAG2: one table check per moved root. `override-fast-path-miss` forgets the table on a
        // transaction's rows-only path (the redraw path still composes it).
        let ov = !self.overrides.is_empty() && !(self.ov_sabotage.fast_path_miss && self.in_apply);
        match (ov, !self.static_render.bakes.is_empty()) {
            (false, false) => self.move_rec::<false, false>(state, id, &parent_xf, parent_mod),
            (true, false) => self.move_rec::<true, false>(state, id, &parent_xf, parent_mod),
            (false, true) => self.move_rec::<false, true>(state, id, &parent_xf, parent_mod),
            (true, true) => self.move_rec::<true, true>(state, id, &parent_xf, parent_mod),
        }
    }

    fn move_rec<const OV: bool, const STATIC: bool>(
        &mut self,
        state: &ResolvedState,
        id: Id,
        parent_xf: &Xform,
        parent_mod: [f32; 4],
    ) -> bool {
        // The ancestor-chain check already validated this bake before row updates. Its
        // synthetic entry stays attached; held member records must not be visited or moved.
        if STATIC && self.static_render.bakes.contains_key(&id) {
            return true;
        }
        let Some(it) = state.items.get(&id) else {
            return true;
        };
        if !it.visible || it.visibility_layer & self.viewport.cull_mask == 0 {
            return true;
        }
        let ov = if OV { self.overrides.get(&id).copied() } else { None };
        if ov.is_some_and(|o| !o.visible) {
            return true;
        }
        if it.clip && !self.sabotage.ignore_clip {
            return false;
        }
        #[allow(unused_mut)]
        let mut modulate = mul4(self.display_local(id, it).modulate, parent_mod);
        if let Some(o) = ov {
            modulate = mul4(modulate, o.modulate);
        }
        let was_visited = self
            .items
            .get(&id)
            .is_some_and(|r| r.walked == self.walk_serial);
        if (modulate[3] < 0.007) == was_visited {
            // Crossing the alpha cut changes what draws.
            return false;
        }
        if !was_visited {
            return true;
        }
        let mut final_xf = geom::mul(parent_xf, &self.display_local(id, it).xform);
        let mut own_xf: Option<Xform> = None;
        if let Some(o) = ov {
            if self.ov_sabotage.no_inherit {
                own_xf = Some(geom::mul(&o.xform, &final_xf));
            } else {
                final_xf = geom::mul(&o.xform, &final_xf);
            }
        }
        // UIT: the item's own draw transform under `use_identity_transform` is its canvas's, which
        // a parent's move does not change.
        let identity = it.use_identity_transform && !self.sabotage.ignore_identity_transform;
        let draw_xf = match self.items.get(&id) {
            Some(rec) if identity => self
                .canvas_xform(state, rec.canvas)
                .unwrap_or(self.viewport.global_xform),
            _ => own_xf.unwrap_or(final_xf),
        };
        if let Some(rec) = self.items.get(&id) {
            let rect = if it.custom_rect {
                it.custom_rect_rect
            } else {
                rec.lowered.rect
            };
            let vp = [
                0.0,
                0.0,
                self.viewport.width as f32,
                self.viewport.height as f32,
            ];
            let on = geom::intersects_inclusive(&vp, &geom::xform_rect(&draw_xf, &rect));
            if on != rec.on_screen {
                // Moving on or off screen changes what is attached: the walk decides, unless it
                // parked (PH2): then the item's entry is flipped in place and re-assembled.
                if !self.parking {
                    return false;
                }
                let serial = self.walk_serial;
                let at = rec.attach_at;
                if let Some(rec) = self.items.get_mut(&id) {
                    rec.on_screen = on;
                }
                if at.0 == serial && !self.park_stale {
                    if let Some(a) = self.attach.get_mut(at.1 as usize) {
                        if a.item == id && a.would_emit {
                            a.parked = !on;
                            a.emit = on;
                            self.move_attach = true;
                        }
                    }
                }
            }
        }
        let ignore_canvas_modulate = self.sabotage.ignore_canvas_modulate;
        if let Some(rec) = self.items.get_mut(&id) {
            rec.final_xform = final_xf;
            rec.draw_xform = draw_xf;
            rec.child_modulate = modulate;
            rec.canvas_modulate = if rec.unshaded || rec.program_bound {
                WHITE
            } else {
                canvas_modulate(state, rec.canvas, ignore_canvas_modulate)
            };
        }
        self.write_row(state, id);
        for &c in &it.children {
            if !self.move_rec::<OV, STATIC>(state, c, &final_xf, modulate) {
                return false;
            }
        }
        true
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
mod static_shader_tests {
    use super::*;

    fn applier() -> Applier {
        Applier::new(Viewport {
            width: 64,
            height: 32,
            clear: [0.0; 4],
            global_xform: geom::IDENTITY,
            cull_mask: u32::MAX,
            format: gsw_canvas_draw_list::Format::Rgb10A2,
        })
    }

    #[test]
    fn shader_time_pin_rounds_holds_clears_and_survives_rebuild() {
        let mut state = ResolvedState::empty(10);
        let store = PayloadStore::default();
        let delta = TxDelta::default();
        let mut a = applier();
        let first = 1.234567890123_f64;
        state.shader_time = Some(first);
        a.apply(&state, &delta, &store);
        let pin = a.list.shader_time;
        assert_eq!(pin.to_bits(), (first as f32).to_bits());
        a.pinned_shader_time = Some(pin);
        state.shader_time = Some(9.87654321);
        a.apply(&state, &delta, &store);
        assert_eq!(a.list.shader_time.to_bits(), pin.to_bits());
        let mut rebuilt = applier();
        rebuilt.pinned_shader_time = Some(pin);
        rebuilt.apply(&state, &delta, &store);
        assert_eq!(rebuilt.list.shader_time.to_bits(), pin.to_bits());
        rebuilt.pinned_shader_time = None;
        rebuilt.apply(&state, &delta, &store);
        assert_eq!(
            rebuilt.list.shader_time.to_bits(),
            (9.87654321_f64 as f32).to_bits()
        );
        state.shader_time = Some(-0.0);
        rebuilt.apply(&state, &delta, &store);
        assert_eq!(rebuilt.list.shader_time.to_bits(), (-0.0_f32).to_bits());
    }

    #[test]
    fn shader_time_absent_keeps_zero_and_preserves_pin_and_sabotage() {
        let mut state = ResolvedState::empty(10);
        let store = PayloadStore::default();
        let delta = TxDelta::default();
        let mut a = applier();
        a.apply(&state, &delta, &store);
        assert_eq!(a.list.shader_time.to_bits(), 0.0_f32.to_bits());
        assert_eq!(a.pinned_shader_time, None);
        a.pinned_shader_time = Some(3.5);
        a.apply(&state, &delta, &store);
        assert_eq!(a.list.shader_time.to_bits(), 0.0_f32.to_bits());
        assert_eq!(a.pinned_shader_time, Some(3.5));
        state.shader_time = Some(7.0);
        assert!(a.reapply(&state, &store));
        assert_eq!(a.list.shader_time.to_bits(), 3.5_f32.to_bits());
        a.sabotage.shader_time_frozen = true;
        a.apply(&state, &delta, &store);
        assert_eq!(a.list.shader_time.to_bits(), 0.0_f32.to_bits());
    }
}

#[cfg(test)]
mod accept_names_tests;

#[cfg(test)]
mod material_tween_tests;

#[cfg(test)]
mod occlusion_tests;

impl Applier {
    /// PH2: where each entry landed, for a later move's parking flip. Any edit of `attach` after
    /// a walk (the static bake's prefix splice) must call this again, or the flip reads a stale
    /// index and silently skips an item moving on screen.
    pub(super) fn record_attach_positions(&mut self) {
        if !self.parking {
            return;
        }
        let serial = self.walk_serial;
        for (k, a) in self.attach.iter().enumerate() {
            if let Some(rec) = self.items.get_mut(&a.item) {
                rec.attach_at = (serial, k as u32);
            }
        }
    }
}

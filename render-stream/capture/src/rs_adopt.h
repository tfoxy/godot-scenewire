// The arm-time late-join adoption pass.
//
// Under GRC_ADOPT=arm a capture that arms after the scene exists (a modder's runtime
// `GDExtensionManager.load_extension`, or any route whose main scene drew before the extension
// armed, Q1a) registers every canvas, canvas layer and canvas item reachable from the root window
// with origin `adopted`, so its first transaction equals what a capture armed at the scene's birth
// would have published (D15.1, modulo Q2's exception list). Two halves:
//
//   - the walk (adopt_at_arm): read-only ClassDB method binds over the node tree, in tree order
//     (internal children included), never a RenderingServer slot -- headless keeps the canvas
//     state but exposes no getters for it (D3). It fills an AdoptPlan.
//   - the application (apply_adopt_plan): engine-free. It drives the mirror through the same
//     setters the hooks call (Mirror::adopt_canvas / adopt_item, then set_parent, set_transform
//     ...), each only where the hooks would have been called, so "adoption declares exactly what
//     the hooks would have declared" (D5's rule) holds by construction, and the unit test
//     (test/rs_adopt_test.cpp) drives it with no engine.
//
// After the application the walk asks the engine for exactly the two things a running game asks
// for constantly (D3): `queue_redraw()` on every adopted item (the next MessageQueue flush re-sends
// `clear`, every command and a Control's transform, custom rect and clip through the hooks,
// before the frame callback publishes, D4) and the top-level re-raise `_top_level_raise_self`,
// called synchronously on every member of each canvas group in tree order (G8a "As built": the
// same calls, in the same order, that the deferred `SceneTree.call_group_flags` D3 names would
// make at the flush, without building Variant arguments for a vararg bind).
//
// Not adopted, by design (each stays typed by the mirror exactly as an unknown RID is today):
// RS-only items and canvases with no node (the residue: TileMapLayer quadrants, a script's
// `RenderingServer.canvas_item_create`, an embedded subwindow's canvas), and every subtree of a
// non-root viewport. Materials and shaders are G8m's (below).
//
// pre-arm textures, meshes and glyph atlases are adopted lazily, at
// their first reference by a hooked call (materialize, LAR6: called by every hook
// that names a texture or mesh RID, before its mirror tap), with origin `adopted`:
//
//   - a glyph atlas page: found through the TextServer (fonts from ThemeDB and the resource
//     cache, each expanded by Font.get_rids(); a page whose current image is consistent with the
//     dummy's creation copy is confirmed by font_get_glyph_texture_rid == the RID), its bytes
//     font_get_texture_image's current page: adopted_content `current`, source `textserver`;
//   - a CompressedTexture2D (found in the resource cache, where every one lives: it is loaded by
//     path, and the engine never updates one in place): texture_2d_get's copy is its content,
//     `current`, source `cache`;
//   - any other texture (on GL, only a Texture2D class or recorded 2D creation): the
//     dummy's creation-time copy (texture_2d_get), `creation`, source
//     `dummy` -- exact unless the engine updated it in place before arm (an ImageTexture.update,
//     an oversampled atlas page D7 cannot address);
//   - a texture whose first reference is a texture_2d_update: that update's own image, `current`,
//     source `update` (the hooks then apply the update as usual);
//   - a CanvasTexture (LAR1): one the hooks saw created (GRC_ADOPT=arm records it from the vptr
//     store on, armed or not) is adopted from the registry's recorded channels, filter and repeat
//     (rs_registry.h), its channels first; one created before the extension loaded (the residual,
//     design Q3) only from a cached `.tres` CanvasTexture's getters (PM9). A runtime-built
//     CanvasTexture the hooks never saw (a load-late arm) is refused, typed `no-image` (F1);
//   - a mesh: mesh_get_surface per surface and mesh_get_custom_aabb, `creation`, source `dummy`;
//   - a multimesh (LAR2): the registry's recorded allocation (format, colors, custom, indirect,
//     instances), mesh, visible count and custom AABB, and multimesh_get_buffer. No format is
//     guessed: an unregistered multimesh (load-late) is refused `preload-multimesh`; on the dummy
//     host one edited per instance is refused (O3), and one never given a buffer is zeros.
//
// The bytes go through the hooks' own copy path (G8t's host decode, G8kw's worker and hold-back).
// What cannot be read (texture_2d_get returns no image: a placeholder, a proxy, a RID that is no
// dummy texture, an unregistered CanvasTexture with no cached `.tres`; a registered CanvasTexture
// with no diffuse; a RID that is no mesh) stays the hooks' typed `unknown-texture` / `unknown-mesh`, counted once
// per RID in AdoptResourceStats.
//
// pre-arm materials and shaders are resolved through the
// item's node, at arm (every adopted item's material, before the plan is applied, and its
// instance parameters after) and lazily at the next frame boundary (a hooked call named an
// unknown material or shader: a post-arm item given a pre-arm material, a post-arm material on a
// pre-arm Shader, a CanvasItemMaterial mode first used before arm), before the transaction is
// formed. The node map is the walk's, kept current by a custom callable on SceneTree.node_added.
//
//   - a ShaderMaterial's Shader: its code preprocessed by a capture-owned temporary Shader
//     (set_path_cache to the original's path, so relative includes resolve as they did; then
//     set_code(get_code()) and get_rid(), which reaches the hooked shader_create_from_code under
//     the hooks' reentrancy flag, D4), its default textures; a preprocessing that left an
//     `#include` in the code is the typed `shader-adopt-include` (no code, unsupported);
//   - its parameters: get_shader_parameter for every `uniform` the code declares (a texture
//     value by its RID), as the material_set_param calls that made them;
//   - a CanvasItemMaterial: the template code for its mode, rebuilt from the getters (D12), and
//     the three particles parameters its constructor sets;
//   - instance parameters: canvas_item_get_instance_shader_parameter over the server's list
//     (RendererCanvasCull keeps them headless), the ones that were set.
// Anything else (a material class with no recipe, a material or shader no node holds: raw
// RenderingServer calls) stays the hooks' `unknown-material` / `unknown-shader`, counted.
#ifndef GRC_RS_ADOPT_H
#define GRC_RS_ADOPT_H

#include "rs_dev_paths.h"
#include "rs_warm.h"
#include "rs_refusal.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "rs2_snapshot.h"
#include "rs_reload.h"

namespace grc {
namespace rs {

class Mirror;

// What the adoption walk found and did, for `result.json`.
struct AdoptStats {
  bool ran = false;
  std::string error;            // empty, or why the walk adopted nothing (a missing object)
  std::uint32_t canvases = 0;   // canvases adopted (one per adopted CanvasLayer)
  std::uint32_t layers = 0;     // CanvasLayer nodes adopted
  std::uint32_t items = 0;      // CanvasItem nodes adopted
  std::uint32_t residue = 0;    // RS-only canvas/item RIDs named after arm (filled at result time)
  std::uint32_t hidden = 0;     // adopted items not visible in tree at arm (no commands until shown)
  std::uint32_t top_level = 0;  // canvas-group members re-raised (_top_level_raise_self)
  std::uint32_t redraws = 0;    // queue_redraw requests made
  std::uint32_t canvas_modulates = 0;  // canvases given a CanvasModulate colour
  std::uint32_t lights = 0;             // Light2D nodes declared (canvas-light, sticky)
  std::uint32_t non_root_viewports = 0; // viewport subtrees not adopted (non-root-viewport; 0
                                        //   when viewports are live and every one resolved)
  std::uint32_t viewports_adopted = 0;  // VS2: non-root viewports adopted (viewports live)
  std::uint32_t viewport_layers = 0;    // VS2: adopted CanvasLayers attached to a non-root viewport
  std::uint32_t materials = 0;          // adopted items with a material (resolved by G8m)
  std::uint32_t canvas_groups = 0;      // CG1: items given a canvas group (clip_children/CanvasGroup)
  std::uint32_t backbuffer_copies = 0;  // CG1: BackBufferCopy items given a copy
  std::uint32_t identity_transforms = 0;  // UIT: global-coordinate CPUParticles2D items
  std::uint64_t walk_ns = 0;   // the read-only tree walk
  std::uint64_t apply_ns = 0;  // the mirror application
  std::uint64_t engine_ns = 0; // the redraw requests and the re-raises
  std::uint64_t total_ns = 0;
};

// The sabotages that act on the walk.
enum class AdoptSabotage : std::uint8_t {
  None,
  SkipState,   // adopt-skip-state: structure without transforms, modulate or self-modulate
  NoRedraw,    // adopt-no-redraw: no queue_redraw (commands never re-sent)
  SkipLayers,  // adopt-skip-layers: CanvasLayer canvases left unknown
};

struct AdoptConfig {
  // The capture host's frame counter at arm, dated into the session's `adoption.frame` (>= 1).
  // Since G8a it is the main-loop iteration the walk runs in (entry.cpp aligns the capture's
  // frame counter with Engine.get_process_frames() under GRC_ADOPT=arm).
  std::uint64_t arm_frame = 1;
  AdoptSabotage sabotage = AdoptSabotage::None;
  // Adopt back-buffer state only when its setter is hooked, so the session can also track
  // changes to that state after adoption.
  bool canvas_group = false;        // canvas_item_set_canvas_group_mode is hooked
  bool copy_to_backbuffer = false;  // canvas_item_set_copy_to_backbuffer is hooked
  // UIT: canvas_item_set_use_identity_transform is hooked
  bool identity_transform = false;
  bool light_mask = false;
};

// One adopted CanvasLayer (D5 "Per layer"), in tree order.
struct AdoptedLayer {
  std::uint64_t canvas = 0;    // CanvasLayer.get_canvas()
  std::uint64_t viewport = 0;  // the viewport it attaches to (custom viewport, else its own)
  rs2::Xform xform = rs2::kIdentityXform;  // CanvasLayer.get_transform()
  std::int32_t layer = 1;      // CanvasLayer.get_layer()
  std::int32_t index = 0;      // Node.get_index(): the stacking sublayer (canvas_layer.cpp:206)
  bool follow_viewport = false;
  float follow_scale = 1.0f;
  std::uint64_t follow_parent = 0;  // the world canvas a following layer parents to
  bool surface = false;  // VS2: `viewport` is a non-root viewport (counted in viewport_layers)
};

// One adopted CanvasItem (D5 "Per item"), in tree order (parents before children).
struct AdoptedItem {
  std::uint64_t rid = 0;     // CanvasItem.get_canvas_item()
  std::uint64_t parent = 0;  // the parent item's RID, or get_canvas() for a canvas-group member
  bool group_member = false; // no parent item: top level, or under a non-CanvasItem / layer
  std::int32_t child_index = 0;  // Node.get_index(true): the draw index of a child item
  rs2::Xform xform = rs2::kIdentityXform;
  rs2::Color4 modulate = rs2::kWhite;
  rs2::Color4 self_modulate = rs2::kWhite;
  bool visible = true;       // is_visible_in_tree(): the RS flag a hooked capture holds
  std::int32_t z_index = 0;
  bool z_relative = true;
  bool behind = false;
  std::uint32_t visibility_layer = 1;
  std::int32_t texture_filter = 0;  // resolved through the parent chain (the node's cache)
  std::int32_t texture_repeat = 0;
  std::uint64_t material = 0;       // get_material()->get_rid(), 0 when none
  bool use_parent_material = false;
  // Node-specific RS state the hooks type (D5's rule), declared as the node would have.
  bool light = false;               // a Light2D: canvas_light_attach_to_canvas(get_canvas())
  std::uint64_t light_canvas = 0;
  std::uint32_t light_mask = 1;
  bool mirroring = false;           // a ParallaxLayer with non-zero mirroring
  float mirroring_xy[2] = {0.0f, 0.0f};
  bool repeat = false;              // a Parallax2D with a non-zero repeat size
  float repeat_xy[2] = {0.0f, 0.0f};
  std::int32_t repeat_times = 1;
  // CG1, each filled only when its hook is planned:
  // the canvas_item_set_canvas_group_mode call the node made (a CanvasItem's clip_children_mode
  // with the RS defaults, or a CanvasGroup's transparent group), and a BackBufferCopy's
  // canvas_item_set_copy_to_backbuffer (rect mode: its rect; viewport mode: Rect2()).
  std::int32_t canvas_group_mode = 0;  // RS CanvasGroupMode; 0 = none (never set)
  float clear_margin = 5.0f;
  bool fit_empty = false;
  float fit_margin = 0.0f;
  bool blur_mipmaps = false;
  bool copy_to_backbuffer = false;
  rs2::Rect4 copy_rect = rs2::kZeroRect;
  // UIT, filled only when its hook is planned: a CPUParticles2D with local_coords false sent
  // canvas_item_set_use_identity_transform(true) (cpu_particles_2d.cpp:110-115). Its RS transform
  // is still whatever Node2D::_update_transform sent (only set_transform skips it), so `xform`
  // stays the node's.
  bool use_identity_transform = false;
};

// VS2 (viewport-surfaces-design.md Q4): one adopted non-root viewport (a SubViewport or a Window,
// embedded or not), in tree order (parents before children). The first block is field for field
// Mirror::AdoptedViewport (rs_mirror.h), kept separate so this header does not depend on the
// mirror's; values are the RenderingServer's (what the hooks would have seen), not the scene enums.
struct AdoptedSurface {
  std::uint64_t rid = 0;     // Viewport.get_viewport_rid()
  std::uint64_t parent = 0;  // the enclosing viewport's RID (the root's RID; the mirror maps it to 0)
  bool active = false;       // SubViewport: in the tree; Window: is_visible()
  std::int32_t width = 0, height = 0;
  bool transparent = false;
  std::int32_t update_mode = 2;  // RS viewport_get_update_mode
  std::int32_t clear_mode = 0;   // SubViewport.get_clear_mode (RS enum, same values); Window: always
  bool disable_2d = false, disable_3d = false;
  bool renders_3d = false;
  std::uint64_t scenario = 0;  // find_world_3d().get_scenario() (0: unknown)
  bool has_camera = false;     // get_camera_3d() is not null
  bool hdr_2d = false;
  std::int32_t msaa_2d = 0;
  std::uint32_t canvas_cull_mask = 0xFFFFFFFFu;
  std::int32_t default_filter = 2, default_repeat = 1;  // RS CanvasItemTextureFilter / Repeat
  bool snap_transforms = false, snap_vertices = false;
  rs2::Xform global_xform = rs2::kIdentityXform;
  std::uint64_t default_proxy = 0;  // get_texture().get_rid()
  // A rendered host's render-target texture RID (the registry's record of viewport_get_texture; 0
  // on the dummy): mapped to this viewport as that hook would have (rt -> its viewport texture).
  std::uint64_t render_target = 0;
  // The viewport's own World2D canvas (find_world_2d().get_canvas()) and its canvas transform, as
  // Viewport's NOTIFICATION_ENTER_TREE attaches it (viewport.cpp:548-550).
  std::uint64_t world_canvas = 0;
  rs2::Xform canvas_xform = rs2::kIdentityXform;
  // False when the world canvas is the root's World2D or one an earlier surface in this plan already
  // claimed: it is attached, not adopted a second time. Apply adopts each claimed canvas once, at
  // the first viewport naming it in application order (wrong-order may apply a sharer first).
  bool adopt_world_canvas = true;
};

struct AdoptPlan {
  // VS2: applied before layers and items (empty unless viewports are live).
  std::vector<AdoptedSurface> viewports;
  std::vector<AdoptedLayer> layers;
  std::vector<AdoptedItem> items;
  // The active CanvasModulate colour per canvas (the first visible-in-tree one in tree order).
  std::vector<std::pair<std::uint64_t, rs2::Color4>> canvas_modulates;
  std::uint32_t non_root_viewports = 0;
};

// Drives `mirror` through the hooks' own setters for every object in `plan` (engine-free). Fills
// the canvas/layer/item/hidden/... counts of `stats`. Viewports first, in tree order (parents
// before children); GRC_VIEWPORT_SABOTAGE=wrong-order applies siblings in reverse tree order.
void apply_adopt_plan(Mirror &mirror, const AdoptPlan &plan, AdoptSabotage sabotage,
                      std::uint64_t frame, AdoptStats *stats);

// True when every method bind the walk needs resolves at its 4.5.1 hash; otherwise names the
// first missing one in `missing` (the stream refuses `adopt-unavailable`).
bool adopt_binds_ready(std::string *missing);
// For engines without custom Callables, the capture singleton receives node_added.
void adopt_set_callback_target(void *target);
void adopt_node_added(void *node);

// True when the caller is the engine's main thread (OS.get_thread_caller_id() ==
// OS.get_main_thread_id()); otherwise describes both ids (the stream refuses `adopt-thread`, D4).
bool adopt_on_main_thread(std::string *detail);

// The engine's main-loop iteration counter now (Engine.get_process_frames(); it advances after
// the frame callback, main.cpp:4852, so it is the 0-based index of the iteration running), or -1.
std::int64_t adopt_engine_process_frames();

// Called once at arm on the main thread, when GRC_ADOPT=arm, after the root query and before the
// size policy (D4): walk, apply to the process-wide mirror, request the redraws and re-raises.
AdoptStats adopt_at_arm(const AdoptConfig &config);

// The adopted item RID -> node ObjectID map the walk built (D11's node map; G8m keeps it current).
const std::unordered_map<std::uint64_t, std::uint64_t> &adopted_item_nodes();

// VS2 (viewport-surfaces-design.md Q3b, Q4): called at stream start (main thread) with
// `viewports live` (all viewport hooks are available and enabled). Live: the arm walk descends into
// non-root viewports, and the node map (CanvasItem RID -> node) is kept current through
// SceneTree.node_added even without GRC_ADOPT=arm, for the node route. Not live: today's behaviour.
// The connection leaves with the stream (adopt_resources_end).
void adopt_set_viewports_live(bool live);
// VS2 (Q3b(3)): the node route, main thread, each armed frame before the snapshot: every unresolved
// proxy a live item's command names, not yet tried, is looked up through the item's node (its
// Texture2D-valued properties, one Resource level deeper: an AtlasTexture's atlas, a ShaderMaterial's
// shader_parameter/*, a StyleBoxTexture's texture) for a ViewportTexture whose RID is the proxy, then
// its scene's viewport; the result goes to Mirror::proxy_node_route_result. Returns the proxies bound.
// Before that, each such proxy whose current registry base became resolvable (a placeholder, a
// render target, a plain texture materialized now) is re-resolved through hooks_reresolve_proxy.
// No-op when not live; GRC_VIEWPORT_SABOTAGE=no-node-route skips only the node route.
std::size_t resolve_unresolved_proxies(std::uint64_t frame);

// ------------------------------------------------------------------- G8r: resources by RID

// GRC_ADOPT_FAULT (G8r's fault knob, not a GRC_SABOTAGE kind: a new kind is a wire change, as
// G8kw's GRC_TEXTURE_WORKER_FAULT; the bug each models would not declare itself either).
enum class AdoptFault : std::uint8_t {
  None,
  NoResources,     // no-resources: nothing adopted lazily (G8a's typed refusals come back)
  AtlasFromDummy,  // atlas-from-dummy: atlas pages read from the dummy's stale copy, still
                   // declared `current`
  ClaimCurrent,    // claim-current: every adopted texture and mesh declared `current`
  // no-include-path: the temporary Shader gets no path, so
  // a relative #include cannot resolve and its shader is the typed shader-adopt-include.
  NoIncludePath,
  // PM7: no-particles: no pre-arm emitter is adopted (the pre-PM7 capture: every draw of one is
  // unknown-particles).
  NoParticles,
  // the registry's knobs, read before the vptr store
  // (rs_registry.h RegistryFault); lazy adoption ignores them until LAR1-LAR5 read the registry.
  // registry-off: the registry records nothing (a deferred leg turns into a load-late one).
  RegistryOff,
  // registry-keep-freed: the free hook keeps the registry entry (fails registry-live-bound).
  RegistryKeepFreed,
  // LAR2: registry-mm-stride: a multimesh adoption ignores the recorded format, colors and custom
  // and guesses them from the buffer's per-instance stride, as PM9 did (the 12-float stride reads
  // as 2d + colors: 2d + custom and 3d are misread; fails mm-registry-exact).
  RegistryMmStride,
  // LAR3: registry-skip-params: material_set_param is not recorded, so a material adopted from the
  // registry publishes no parameters (fails param-parity on a deferred leg).
  RegistrySkipParams,
  // LAR4: registry-drop-binding: material_create_from_shader's and material_set_shader's shader is
  // not recorded, so a registered process material has no binding and falls to the placeholder
  // (fails pt-registry-real-shader on a deferred leg).
  RegistryDropBinding,
  // LAR5: registry-skip-particles: the particles setters are not recorded, so an emitter is adopted
  // with a fresh emitter's configuration (no amount, no process material, no draw pass) and draws
  // nothing (fails pt-late-lifecycle on a deferred leg).
  RegistrySkipParticles,
  // LAR6: registry-queue-drop: the frame boundary discards the off-main pending queue, so a texture
  // (or mesh, multimesh, emitter) first referenced from a loader thread is never adopted, as before
  // LAR6 (fails res-late-adopt on deferred g8res, whose loader-thread reference nothing else makes).
  RegistryQueueDrop,
  ReloadOff,
  ReloadSkipVerify,
  SkipHtrRestore,
  WarmOff,
  HoldOff,
  HoldOffSkipRepublish,
};

// Parses GRC_ADOPT_FAULT (null or "" -> None). False with `error` set for any other value, or
// for a fault without GRC_ADOPT=arm (`adopt` false).
bool parse_adopt_fault(const char *value, bool adopt, AdoptFault *out, std::string *error);
const char *adopt_fault_name(AdoptFault fault);
bool holds_dropped_by_fault();
enum class RecoverPath { Replace, Update };
bool adopt_texture_refused(std::uint64_t rid);
// True when texture_replace may register `rid`, a target the mirror does not know: adoption is on
// and nothing says `rid` names something other than a 2D texture.
bool adopt_texture_replace_registers(std::uint64_t rid);
// The target was registered from its replacement: the staged queue no longer owes it a read-back.
void adopt_texture_replaced(std::uint64_t rid, const RecoverInfo &info);
void adopt_texture_recovered(std::uint64_t rid, RecoverPath path, std::uint64_t frame,
                             const RecoverInfo &info);
std::string adopt_refusals_json(std::uint64_t arm, std::uint64_t frame);

// Attached-only first-publication staging. The clock seam is for deterministic budget tests.
struct AdoptStageStats {
  std::uint64_t budget_us = 4000;
  std::uint64_t queue_at_arm = 0;  // first-reference inventory before the first drain
  std::uint64_t queued = 0;
  std::uint64_t frames_to_drain = 0;
  std::uint64_t max_frame_us = 0;
  std::uint64_t max_texture_us = 0;
  std::uint64_t readback_bytes = 0;  // logical source image bytes read by texture_2d_get
  std::uint64_t arm_to_first_publish_us = 0;
  std::uint64_t pending = 0;
};
void adopt_stage_begin(std::uint64_t budget_us, std::uint64_t arm_ns,
                       std::uint64_t (*clock)() = nullptr);
// Called only on attachment lifecycle boundaries and existing attached frame callbacks.
void adopt_census_attach(bool dummy_host);
void adopt_census_detach();
void adopt_census_frame(std::uint64_t budget_us, std::uint64_t (*clock)() = nullptr);
// Main-thread census slice; the optional clock supports deterministic deadline tests.
bool adopt_census_step(std::uint64_t deadline, std::uint64_t (*clock)() = nullptr);
#ifdef GRC_ADOPT_TEST
std::vector<std::string> adopt_census_test_snapshot();
#endif
bool adopt_stage_holds_publish();
void adopt_stage_published();
AdoptStageStats adopt_stage_stats();

// What lazy resource adoption did (result.json stream.gate8.adopt_stats.resources).
struct AdoptResourceStats {
  std::uint32_t textures = 0;          // adopted textures, every source
  std::uint32_t textures_reload = 0;   // ... from a verified arm-time reload
  std::uint32_t textures_current = 0;  // ... declared current
  std::uint32_t textures_creation = 0; // ... declared creation
  std::uint32_t textures_canvas = 0;   // ... canvas textures, every source:
  std::uint32_t canvas_registry = 0;   //   LAR1: from the registry's recorded channels
  std::uint32_t canvas_residual = 0;   //   PM9: from a cached `.tres` (unregistered: pre-load)
  std::uint32_t atlas_pages = 0;       // ... of which TextServer readbacks
  std::uint32_t compressed = 0;        // ... of which CompressedTexture2D (resource cache)
  std::uint32_t from_update = 0;       // ... of which first met as a texture_2d_update
  std::uint32_t decoded = 0;           // ... whose payload is a host decode (G8t)
  std::uint32_t textures_registry = 0; // LAR6: ... registered and never updated (the registry's
                                       //   `updated` bit clear): current, no census, no TextServer
  std::uint32_t textures_refused = 0;  // RIDs nothing could read: unknown-texture stays; typed:
  std::uint32_t refused_no_image = 0;  //   unregistered, no image, no cached `.tres` (F1)
  std::uint32_t refused_canvas_empty = 0;  // a registered CanvasTexture with no diffuse set
  std::uint32_t refused_not_2d_unproven = 0;  // GL: no Resource class or recorded 2D creation
                                              //   proves the RID 2D, so the getter is not called
  std::uint32_t node_proven = 0;       // GL: proven 2D by the drawing node's `texture` property
                                       //   (that Resource's class, its RID equal to the drawn one)
  std::uint32_t refused_viewport = 0;  // VS2: a viewport/render-target RID drawn directly (never
                                       //   read back: texture_2d_get on it is not a texture's image)
  std::uint32_t proxies = 0;           // VS2: registered TextureProxy RIDs handed to adopt_proxy:
  std::uint32_t proxies_viewport = 0;  //   ... with a recorded (adjacency) viewport
  std::uint32_t proxies_render_target = 0;  // ... whose base is a known viewport's render target
  std::uint32_t proxies_base = 0;      //   ... with another recorded non-null base
  std::uint32_t proxies_reresolved = 0;  // VS2: unresolved proxies re-resolved from the registry
                                         //   before the node route (their base adopted first)
  std::uint32_t proxies_unbased = 0;   //   ... with neither (the node route's)
  std::uint32_t node_route_passes = 0;   // VS2: resolve_unresolved_proxies calls with work
  std::uint32_t node_route_items = 0;    //   item nodes inspected
  std::uint32_t node_route_bound = 0;    //   proxies bound to a viewport
  std::uint32_t node_route_missed = 0;   //   proxies reported not found
  std::uint64_t node_route_ns = 0;       //   time in the node route
  std::uint32_t meshes = 0;            // adopted meshes (creation)
  std::uint32_t mesh_surfaces = 0;
  std::uint32_t meshes_refused = 0;    // RIDs mesh_get_surface_count could not read
  std::uint32_t multimeshes = 0;       // adopted multimeshes (LAR2: every one from the registry)
  std::uint32_t multimeshes_refused = 0;  // multimesh RIDs nothing could adopt; typed (LAR2):
  std::uint32_t refused_preload_multimesh = 0;  // not registered: older than the hooks (F1)
  std::uint32_t refused_mm_edited_dummy = 0;    // instance setters on the dummy host (design O3)
  std::uint32_t refused_mm_buffer = 0;  // the buffer getter's size is not the recorded allocation's
  // LAR6 (design R4, "Off-main references"): references from another thread to a kind that needs a
  // getter (texture, mesh, multimesh, and an emitter, whose draw-pass meshes do), queued once each
  // and drained at the frame boundary on the main thread.
  std::uint32_t offmain_queued = 0;    // distinct RIDs queued
  std::uint32_t offmain_drained = 0;   // ... materialized at a frame boundary
  std::uint32_t offmain_adopted = 0;   // ... of which the mirror knows afterwards
  std::uint32_t offmain_dropped = 0;   // ... discarded (registry-queue-drop) or freed while queued
  std::uint32_t refused_live = 0;      // LAR6: the one refused map's entries (RID -> reason) now
  std::uint32_t fonts = 0;             // TextServer font RIDs the census found
  std::uint32_t cached_compressed = 0; // CompressedTexture2D RIDs the census found
  std::uint32_t cache_paths = 0;       // resource paths the census listed
  std::uint32_t census_imported_hits = 0;  // cached paths under res://.godot/imported/
  std::uint64_t census_slices = 0;     // slices spent on this census
  std::uint64_t census_ns = 0;         // the one-time census (fonts, resource cache)
  std::uint64_t census_slice_max_ns = 0;
  std::uint64_t census_unit_max_ns = 0;
  std::string census_unit_max_kind;
  std::string census_unit_max_path;
  std::uint32_t census_unit_max_entries = 0;  // entries in a listing batch, otherwise zero
  std::string census_listing_mode;
  std::uint64_t lookup_ns = 0;         // every adoption's read-back, census excluded
};

// Starts lazy adoption for this stream (GRC_ADOPT=arm, after the walk; the TextServer and
// resource-cache reads run on the main thread only, any other thread gets the dummy's copy).
// Ends with the stream.
// `dummy_host`: the RenderingServer is the dummy (a headless display server), whose multimesh
// instance setters are no-ops and whose buffer getter holds only the last set_buffer (LAR2, O3).
void adopt_resources_begin(AdoptFault fault, bool dummy_host = false);
void adopt_resources_end();
// Main-thread arm pass, before the walk can name textures. Evidence is per arm.
ReloadStats adopt_reload_at_arm();
WarmStats adopt_warm_at_arm(std::uint64_t arm_t0_ns, const std::string &workers);
bool adopt_warm_poll();
// render-stream.md "Resource hint and unhint records", the `warm` source: each warm entry whose body is at rest
// now (a finished, well-predicted worker or a synchronous copy) and not in `cursor->offered` yet, with the
// settled copy and body adoption would publish (nothing is copied, decoded or hashed). Its RID is
// added to `cursor->offered`. Main thread.
struct WarmHint {
  std::uint64_t rid = 0;
  PayloadCopy copy;
  PayloadPtr body;
};
// What one consumer has taken. The warm entries are walked again only after one was inserted;
// between insertions only `pending` (entries whose worker had not settled) is looked at.
struct WarmHintCursor {
  std::unordered_set<std::uint64_t> offered;
  std::vector<std::uint64_t> pending;
  std::uint64_t insertions = 0;  // the warm insertions `pending` accounts for
  std::uint64_t examined = 0;    // entries looked at, over every call
};
void adopt_warm_hint_sources(WarmHintCursor *cursor, std::vector<WarmHint> *out);
// Whether the warm entry of `rid` is still one adoption would take (present, and not stale).
bool adopt_warm_alive(std::uint64_t rid);
WarmStats adopt_warm_stats();
void adopt_warm_cancel();
WarmStats adopt_warm_finish();
#if SCENEWIRE_DEV_PATHS
std::string adopt_warm_json(std::uint64_t arm_index, std::uint64_t frame);
#endif
std::size_t adopt_warm_entries_held();
std::uint64_t adopt_warm_cache_bytes();
ReloadStats adopt_reload_finish();
// Restore only released path-less textures, before the mirror is freed at disarm.
// Shutdown skips every engine call once the root has been finalized.
HtrRestoreStats adopt_htr_restore(AdoptFault fault, bool root_finalized = false);
// Main-thread frame boundary only; no capture lock is held across an engine call.
struct EvictDrainResult { std::size_t examined = 0, released = 0; std::uint64_t us = 0; };
EvictDrainResult adopt_evict_drain(std::size_t max, std::uint64_t frame);
std::size_t adopt_reload_sources_held();
#if SCENEWIRE_DEV_PATHS
std::string adopt_reload_json(std::uint64_t arm_index, std::uint64_t frame);
#endif
// LS3: after adopt_resources_end at a disarm, frees what the arm left: the refused map, the
// census, the off-main queue, the emitter waits, the material residuals, the walk's lists and
// (with no tag acquire holding it) the node map. Returns the entries it freed.
// Process-lifetime inventory, released only when the extension unloads.
void adopt_process_reset();
std::size_t adopt_release();
// LS3: what adopt_release would free now (the disarm's accounting).
std::size_t adopt_held();
bool adopt_resources_active();
AdoptResourceStats adopt_resource_stats();

// what a hooked call's argument names, for materialize().
enum class TextureProof : std::uint8_t { Unknown, Proven, Disproven };

enum class RefKind : std::uint8_t {
  Texture,          // a texture or CanvasTexture (a draw, a channel, a parameter, a replace)
  Mesh,             // a mesh (add_mesh, a multimesh's mesh, a draw pass)
  Multimesh,        // add_multimesh
  Shader,           // material_create_from_shader, material_set_shader
  Material,         // canvas_item_set_material
  ProcessMaterial,  // particles_set_process_material, an adopted emitter's recorded material
  Particles,        // add_particles
};

// LAR6 (design R4; M9 folded in, every adopt_*_ref before it merged): the one adoption entry. Called
// by a hook before its mirror tap (and by the walk, the queues and an adoption's dependencies):
// adopts `rid` when it is non-null, lazy adoption is active, the mirror does not know it and the
// stream has not refused it (the one refused map). Cheap otherwise (one atomic load). It dispatches
// on the kind the registry recorded within the reference's family: a CanvasTexture from its recorded
// channels, a registered texture with its `updated` bit, a multimesh from its recorded allocation,
// a shader, material or emitter from its record; an unregistered RID goes to the residual path
// (design Q3). Off the main thread a kind that needs a getter (texture, mesh, multimesh, emitter) is
// queued, deduplicated, and materialized by adopt_frame_drain(); registry-only kinds (shader,
// material, process material) materialize on the calling thread. True when the mirror knows `rid`
// afterwards (false when queued).
// Texture proof is carried only for cold references, through off-main/staging queues.
// Only a Resource class or recorded 2D creation proves dimensionality; declarations do not.
// `item` (a draw's canvas item, 0 for none) lets the GL guard read the drawing node's `texture`
// property, the Resource Object itself, before refusing an otherwise unproven RID.
// A point-light reference tracks an off-main readback until it settles, since its
// unsupported-texture report is sticky.
bool materialize(std::uint64_t rid, RefKind ref, TextureProof proof = TextureProof::Unknown,
                 std::uint64_t item = 0, bool track_light_pending = false);

// texture_replace consumes its source inside the engine call, without a free hook.
// On the main thread, adopt it before forwarding even during staged adoption, and
// cancel any staged read of that RID so it cannot run after the source is freed.
bool materialize_texture_replace_source(std::uint64_t rid);

// LAR6: the frame boundary (entry.cpp's frame callback, main thread, before the transaction is
// formed): the off-main queue, then the material queue (adopt_materials_resolve), then the
// process-material queue (adopt_particles_resolve). A frame that queued nothing costs three atomic
// loads and scans nothing.
void adopt_frame_drain();
// The mirror scans the drains made (Mirror::material_refs_scans + ppm_scans): resolve-queue-only.
std::uint64_t adopt_resolve_scans();
// Called by the free hook: forgets the RID's per-stream adoption refusals (textures, meshes,
// multimeshes, process materials, emitters). The registry's entry goes through its own free tap.
void adopt_resource_freed(std::uint64_t rid);
// The synthetic process shader's key bits (LATE-PPM / LATE-CMBT): the builtin key packed exactly
// (40 bits), so distinct keys never share a reserved RID.
std::uint64_t ppm_key_bits(const rs2::BuiltinParticleProcessMaterial &key);
// Called by the texture_2d_update hook for a whole-image update of a RID the mirror does not
// know: true (and counted as one `current` adoption from an update) when lazy adoption is active
// and not faulted off; the hook then registers the texture from the update's own image.
bool adopt_from_update_begin();

// One surface read back through mesh_get_surface, for hooks_adopt_mesh (pointers valid for the
// call only).
struct AdoptSurface {
  std::int32_t primitive = 0;
  std::uint64_t format = 0;
  std::uint32_t vertex_count = 0;
  std::uint32_t index_count = 0;
  float aabb[6] = {};
  float uv_scale[4] = {};
  const std::uint8_t *vertex = nullptr;
  std::size_t vertex_bytes = 0;
  const std::uint8_t *attribute = nullptr;
  std::size_t attribute_bytes = 0;
  const std::uint8_t *skin = nullptr;
  std::size_t skin_bytes = 0;
  const std::uint8_t *index = nullptr;
  std::size_t index_bytes = 0;
  std::int64_t blend_shape_bytes = 0;  // non-zero when the surface has blend shapes (refused)
};

// ------------------------------------------------------------------- G8m: materials, shaders

// One parameter read back from a material (a Variant the caller keeps alive for the call).
struct AdoptParam {
  std::string name;
  const void *variant = nullptr;
  TextureProof texture_proof = TextureProof::Unknown;  // Retained across Object -> RID conversion.
};

// The two material-adoption sabotages.
enum class AdoptMaterialSabotage : std::uint8_t {
  None,
  RawShaderCode,  // adopt-raw-shader-code: an adopted shader publishes get_code() unpreprocessed
  SkipParams,     // adopt-skip-params: adopted materials and items publish no parameters
};

// One `uniform` declaration a shader's code makes (instance and global uniforms excluded).
struct UniformDecl {
  std::string name;
  bool sampler = false;  // a sampler type (its default texture is a shader default)
  // FOG-U: the declared type and default, so an adopted emitter can supply a uniform the shader
  // declares with a default that no material setter ever set. `kind` selects the Variant to build;
  // `components` is 1..4 (Float/Int/Bool are scalar, Vector is vec2..vec4). `default_` is valid
  // when `has_default`.
  enum class Kind : std::uint8_t { None, Float, Int, Bool, Vector };
  Kind kind = Kind::None;
  std::int32_t components = 0;
  float default_[4] = {0.0f, 0.0f, 0.0f, 0.0f};
  bool has_default = false;
};
// The token scan G8m reads parameter names with: `//` and `/* */` comments skipped, `uniform`
// preceded by `instance` or `global` skipped, an optional precision qualifier, then the type and
// the name. FOG-U: it also reads the type's kind/component count and a `= default` literal
// (a scalar, `true`/`false`, or a `vecN(...)` constructor, splatted on a single argument). Engine-free.
std::vector<UniformDecl> scan_uniforms(const std::string &code);
// True when `code` still holds an `#include` directive (a line whose first token is #include):
// the preprocessor failed and left the source as it was (Q5's shader-adopt-include).
bool has_include_directive(const std::string &code);

// What material adoption did (result.json stream.gate8.adopt_stats.material_adoption).
struct AdoptMaterialStats {
  std::uint32_t materials = 0;             // adopted materials, every source
  std::uint32_t materials_registry = 0;    // ... from the registry's recorded shader and params
  std::uint32_t shader_materials = 0;      // ... ShaderMaterial (residual: the node's getters)
  std::uint32_t canvas_item_materials = 0; // ... CanvasItemMaterial (residual)
  std::uint32_t at_arm = 0;                // ... adopted by the walk (the rest lazily)
  std::uint32_t materials_refused = 0;     // material refs nothing could resolve (counted once)
  std::uint32_t shaders = 0;               // adopted shaders, every source
  std::uint32_t shaders_registry = 0;      // ... from the registry's recorded code (LAR3)
  std::uint32_t shaders_builtin = 0;       // ... CanvasItemMaterial templates (D12)
  std::uint32_t shaders_include_refused = 0;  // ... shader-adopt-include
  std::uint32_t shaders_lazy = 0;          // material shaders resolved at a frame boundary
  std::uint32_t shaders_refused = 0;       // material-shader refs nothing could resolve
  std::uint32_t params = 0;                // material parameters published
  std::uint32_t default_textures = 0;      // shader default textures published
  std::uint32_t instance_params = 0;       // item instance parameters published
  std::uint32_t resolve_passes = 0;        // frame boundaries with pending references
  std::uint32_t pending_refs = 0;          // LAR3: references taken from the mirror's queue
  std::uint32_t nodes_added = 0;           // CanvasItems node_added mapped after arm
  // LATE-RES (gap #5): a pre-arm CanvasItem that was not in the tree at arm, adopted at its first
  // node_added after the arm (a pooled node re-entering the tree), instead of staying unknown.
  std::uint32_t items_adopted = 0;
  bool node_map_connected = false;         // SceneTree.node_added connected
  std::uint64_t arm_ns = 0;                // the walk's material and instance-parameter reads
  // Arm-only exclusive phases: sum the ten top-level *_ns fields to recover arm_ns.
  // Shader cached includes retained registry code and already-known shaders; readback is the
  // server getter path; preprocessed is the temporary Shader path. Counts are phase entries.
  std::uint64_t arm_tag_node_map_ns = 0;
  std::uint64_t arm_resolve_pending_ns = 0;
  std::uint64_t arm_shader_cached_ns = 0;
  std::uint64_t arm_shader_readback_ns = 0;
  std::uint64_t arm_shader_preprocessed_ns = 0;  // sum of the seven sub-phases below
  std::uint64_t arm_shader_get_code_ns = 0;
  std::uint64_t arm_shader_temp_setup_ns = 0;
  std::uint64_t arm_shader_temp_set_code_ns = 0;
  std::uint64_t arm_shader_temp_get_rid_ns = 0;
  std::uint64_t arm_shader_temp_free_ns = 0;
  std::uint64_t arm_shader_adopt_ns = 0;
  std::uint64_t arm_shader_defaults_ns = 0;
  std::uint64_t arm_material_params_ns = 0;
  std::uint64_t arm_instance_params_ns = 0;
  std::uint64_t arm_texture_warm_ns = 0;
  std::uint64_t arm_texture_queued_ns = 0;
  std::uint64_t arm_texture_other_ns = 0;
  std::uint32_t arm_resolve_rounds = 0;
  std::uint32_t arm_shader_cached = 0;
  std::uint32_t arm_shader_readback = 0;
  std::uint32_t arm_shader_preprocessed = 0;
  std::uint32_t arm_material_calls = 0;
  std::uint32_t arm_instance_items = 0;
  std::uint32_t arm_texture_warm = 0;
  std::uint32_t arm_texture_queued = 0;
  std::uint32_t arm_texture_other = 0;
  // References include known textures; outcomes count 2D adoptions, including dependencies.
  std::uint32_t arm_texture_references = 0;
  std::uint32_t arm_tag_node_map_calls = 0;
  // Inclusive per-round times contain shader/material/texture phases; do not add to arm_ns.
  std::uint64_t arm_resolve_round_ns[4] = {};
  // Subsets, already included in the texture phase totals above; do not add to arm_ns.
  std::uint32_t arm_texture_in_flight = 0;
  std::uint64_t arm_texture_in_flight_ns = 0;
  std::uint32_t arm_default_textures = 0;
  std::uint64_t arm_default_textures_ns = 0;
  std::uint64_t resolve_ns = 0;            // every frame-boundary resolution
};

// Called by entry.cpp before adopt_at_arm (with the stream's sabotage kind).
// Existing resource events invalidate attachment-local adoption snapshots.
void adopt_materials_forget(std::uint64_t rid);
void adopt_materials_param_changed(std::uint64_t rid, const void *name);
void adopt_materials_attachment_end();
void adopt_materials_configure(AdoptMaterialSabotage sabotage);
const char *adopt_material_sabotage_name(AdoptMaterialSabotage sabotage);
AdoptMaterialStats adopt_material_stats();
// Test-only arm timing clock on the calling thread; nullptr restores the steady clock.
void adopt_materials_test_clock(std::uint64_t (*clock)());
// At arm, once the hook log is open (entry.cpp, after the walk; same main-loop iteration, before
// the first transaction): connects the node map to SceneTree.node_added, resolves every adopted
// item's material and reads the adopted items' instance parameters.
void adopt_materials_at_arm();
// Same materialization contract, with arm-only timing for parameter/default texture references.
bool materialize_param_texture(std::uint64_t rid, bool shader_default = false,
                               TextureProof proof = TextureProof::Unknown);
// canvas2d: after a global shader parameter call, the texture that the sampler global `name` now
// draws is adopted like one a material names. Nothing for any other global.
void materialize_global_texture(const std::string &name);
// canvas2d: the capture holds `resource`, the loaded Resource behind a sampler global's texture
// `rid`. Its class may prove the texture 2D, which GL read-back needs and which a texture loaded
// before the hooks has nothing else to prove. Kept across streams, until the engine frees the
// texture. The global call hooks use it on whichever thread made the call, as long as the caller
// holds the resource: the class test reads only that object, and what it keeps is under locks.
void prove_global_texture(void *resource, std::uint64_t rid);
// The engine frees `rid` (free_rid, or the by-texture of texture_replace): its proof goes. Any
// thread.
void drop_global_texture_proof(std::uint64_t rid);
// How many textures are proved, for tests.
std::size_t global_texture_proof_count();

// item identity through the node map, which is
// reference-counted between adoption and TAG. node_map_acquire_tag() connects SceneTree.node_added
// (unless adoption already has) and fills the map with one tree walk; node_map_release_tag()
// disconnects and clears it unless adoption still holds it. Main thread only.
struct IdentityQuery {
  std::uint32_t fields = 0;  // item_meta::kClass..kPath, kInstanceId, kMouseFilter bits
  bool instance_of_root = false;  // ID3 sabotage instance-of-root
  bool raw_filter = false;        // ID3 sabotage raw-filter (get_mouse_filter)
  std::vector<std::string> groups;
  std::vector<std::string> meta_keys;
};
struct Identity {
  bool node = false;
  std::string field[4];  // class, script, scene, path
  bool has[4] = {false, false, false, false};
  std::vector<bool> in_group;                          // per query group
  std::vector<std::pair<bool, std::string>> meta;      // per query meta key: (has value, value)
  std::uint64_t instance_id = 0;  // ID3: with kInstanceId (the root's under instance-of-root)
  std::uint64_t node_id = 0;      // ID3: the node's own ObjectID, with either v2 field
  std::int32_t mouse_filter = -1;  // ID3: with kMouseFilter; -1 when the node is not a Control
};
bool node_map_acquire_tag(std::string *error);
void node_map_release_tag();
// The query every later item_identity() answers; `before_ready` arms the sabotage
// meta-before-ready (identities resolved in node_added, before the node's _ready).
void tag_set_query(const IdentityQuery &query, bool before_ready);
// False when the map has no live node for `rid` (not in the tree yet, or none at all).
// Re-entry reads also require the node to remain in the tree.
bool item_identity(std::uint64_t rid, Identity *out, bool reentry = false);
void tag_prune_map();
// Main-thread configuration; the node_added hook queues only while TAG is active.
void tag_set_no_reentry(bool sabotage);
// Drains entered RIDs under the node-map lock, reusing the caller's cleared set.
void tag_take_entered(std::unordered_set<std::uint64_t> *out);

// the mouse_filter watch. Per resolved Control,
// one capture callable bound to the item's RID is connected to its `property_list_changed`
// (set_mouse_filter emits it on an actual change, control.cpp:1888-1903); the callback, on any
// thread, only queues the RID. Connected only while a granted viewer (or file sink) asks for
// mouse_filter, and every connection is undone by filter_unwatch_all(), which the host calls when
// the union drops to nothing (live_close_and_stop). Main thread only, but the callback.
// Connects `instance_id`'s property_list_changed once (true when watched, already or now).
bool filter_watch(std::uint64_t instance_id, std::uint64_t rid);
// Forgets a node that is gone (its connections went with it).
void filter_forget(std::uint64_t instance_id);
// The RIDs queued since the last call, each once.
void filter_take_changed(std::vector<std::uint64_t> *out);
// A watched node's mouse_filter value now: false when it is gone. `read_has_point` re-reads the
// script's _has_point (a property_list_changed may be a set_script); else `*has_point` is used.
bool filter_read(std::uint64_t instance_id, bool read_has_point, bool raw, std::int32_t *value,
                 bool *has_point);
// Disconnects every watch and destroys the callables (sabotage leak-connections: the map and the
// callables go, the connections stay); clears the queue. Returns the connections undone.
std::size_t filter_unwatch_all(bool leak);
std::size_t filter_watch_count();
// Callback calls that arrived while no watch was active (after filter_unwatch_all).
std::uint64_t filter_calls_while_off();
// The frame boundary (entry.cpp's frame callback, main thread, before the transaction is
// formed): drains the mirror's pending material and shader references (LAR3: its queue, which
// replaces G8m's epoch scan), from the registry when it holds the RID, otherwise through the node
// map. Cheap when nothing was queued (one atomic load).
void adopt_materials_resolve();

// the hooks' references to a material (canvas_item_set_
// material) or a shader (material_create_from_shader, material_set_shader) the mirror does not
// know. A RID the registry holds is adopted there, on the calling thread (registry-only kinds need
// no getter): a shader from its recorded code and default textures, a material from its recorded
// shader (adopted first) and parameters. True when the mirror knows the RID afterwards. Anything
// else stays the mirror's pending reference, for the residual (G8m's node-map reader, M12-M14).

// PM5 (render-stream.md "Particles"): at the frame boundary
// (after adopt_materials_resolve), keys every `particles`-mode shader of a queued emitter
// (Mirror::take_ppm_candidates, LAR4's queue) through the node map: the drawing item's node is a
// GPUParticles2D whose process_material is a ParticleProcessMaterial with the emitter's material
// RID; its class getters give ParticleProcessMaterial::MaterialKey (_compute_key). One atomic load
// when nothing was queued. A shader it cannot key stays shader-mode (counted unresolved, once per
// shader) until its emitter is queued again (its next draw or binding).
void adopt_particles_resolve();
// LATE-RES (gap #5): adopt_particles_resolve also adopts every pre-arm process material the mirror
// lists as `unknown-material` (Mirror::ppm_unknown_material_candidates) through the node map
// (adopt_ppm), and re-links the emitter's process material, so a builtin-driven receiver simulates
// it.
struct PpmStats {
  std::uint64_t drains = 0;             // LAR4: frame boundaries that found the queue non-empty
  std::uint64_t builtin_resolved = 0;    // shaders keyed
  std::uint64_t builtin_unresolved = 0;  // shaders tried with no ParticleProcessMaterial found
  // LATE-CMBT: a post-arm process material that was `unknown-shader` (its material_create_from_shader
  // / material_set_shader named a pre-arm shader RID) re-keyed through the builtin's synthetic shader.
  std::uint64_t unknown_shader_keyed = 0;
  // LAR4: an unknown-shader process material whose recorded shader is registered: left to the
  // registry (adopt_materials_resolve), never re-keyed to the placeholder.
  std::uint64_t unknown_shader_registered = 0;
  // LATE-RES: a pre-arm process material an emitter was given that was `unknown-material` (its
  // material RID was never adopted) adopted at the frame boundary and re-linked.
  std::uint64_t unknown_material_keyed = 0;
};
PpmStats adopt_particles_stats();

// A pre-arm particle emitter: a
// GPUParticles2D emitter created before arm is adopted lazily, at its first
// canvas_item_add_particles (the walk's queue_redraw makes one for every visible adopted item; a
// pre-arm emitter whose node enters the tree later draws on entry). RenderingServer has no
// particles getter, so the entry is the registry's record of every particles_set_* the hooks saw
// (rs_registry.h RegistryParticles): the configuration, floats and trail poses as the engine
// declared them, the draw passes (each mesh adopted through G8r) and the process
// material (from the registry when registered, RefKind::ProcessMaterial; otherwise the entry is
// unknown-material and adopt_particles_resolve's LATE-RES re-link supplies LATE-PPM's placeholder
// from the drawing node). An emitter the registry does not hold (older than the hooks: F1) is
// refused, typed `preload-particles` (EmitterAdoptStats::refused_preload_particles), and its draws
// stay unknown-particles. LAR6: materialize(rid, RefKind::Particles); off the main thread queued.
// LAR5: the process-material reference site (particles_set_process_material, and an adopted
// emitter's recorded material): a registered process material the mirror does not know is adopted
// from the registry before the call is recorded, so a post-arm emitter given a pre-arm material is
// never unknown-material. Only when registry_on(). LAR6: materialize(rid, RefKind::ProcessMaterial).

struct EmitterAdoptStats {
  std::uint32_t emitters = 0;          // emitters adopted (LAR5: every one from the registry)
  std::uint32_t refused = 0;           // pre-arm emitters a draw named and nothing could adopt
  std::uint32_t refused_preload_particles = 0;  // LAR5 (F1): ... not registered (older than the
                                                // hooks): `preload-particles`
  std::uint32_t meshes = 0;            // draw-pass meshes adopted with an emitter (G8r)
  std::uint32_t ppm_materials = 0;     // ParticleProcessMaterials adopted (every source)
  std::uint32_t ppm_registry = 0;      // LAR4: ... from the registry, with the recorded shader
  std::uint32_t ppm_shaders = 0;       // ... placeholder shaders adopted (one per builtin key)
  std::uint32_t ppm_params = 0;        // ... parameters published
  std::uint32_t ppm_getter_values = 0;  // parameter getters read, including unset textures
  std::uint32_t ppm_getter_missing = 0;  // required parameter getters that could not be bound
  std::uint32_t ppm_refused = 0;       // process materials nothing could adopt (unknown-material)
  std::uint32_t ppm_refused_no_shader = 0;  // ... no shader the mirror can name (the residual:
                                            // older than the hooks, or no recorded binding)
  std::uint32_t ppm_builtin = 0;            // LATE-PPM: ... recovered through the
                                            // particle_process_material builtin's placeholder
  std::uint32_t ppm_refused_material = 0;   // ... the material could not be registered
  std::uint32_t other_materials = 0;   // process materials adopted through G8m's recipe
  std::uint32_t subemitters = 0;       // subemitter links made
  std::uint64_t adopt_ns = 0;          // every adoption, the reads included
};
EmitterAdoptStats adopt_emitter_stats();

// PM5 (GRC_PREDRAW_PUMP=1): connects a capture callable to
// RenderingServer.frame_pre_draw (false, with `*why`, when the binds or the signal are missing).
bool predraw_pump_connect(std::string *why);
void predraw_pump_disconnect();
// The frame callback, before the snapshot: emits frame_pre_draw when the engine did not this
// iteration (true: the pump fired), then clears the flag.
bool predraw_pump_frame();

}  // namespace rs
}  // namespace grc

#endif  // GRC_RS_ADOPT_H

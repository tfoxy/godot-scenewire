#include "rs_dev_paths.h"
#include "rs_opacity.h"
#include "rs_hook_admission.h"
#include "rs_platform.h"
#include "hooks.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <type_traits>

#include "abi.h"
#include "iface.h"
#include "report.h"
#include "rs_canvas_texture_shim.h"
#include "rs_mesh_payload.h"
#include "rs_mirror.h"
#include "rs_standby.h"
#include "rs_particles_shim.h"
#include "rs_registry.h"
#include "rs_resource_log.h"
#include "rs_sha256.h"
#include "rs_shader_clock.h"
#include "rs_shader_payload.h"
#include "rs_texture_decode.h"
#include "rs_texture_cache.h"
#include "rs_texture_delivery.h"
#include "rs_texture_payload.h"
#include "rs_texture_release.h"
#include "rs_evict.h"
#include "rs_payload_rest.h"
#include "rs_texture_worker.h"
#include "rs_variant.h"

#define GRC_HOOKS_INFER_SPEC_COUNT
#include "hooks_internal.h"
#undef GRC_HOOKS_INFER_SPEC_COUNT

namespace grc {

namespace hooks_impl {
void *g_original[kHookCount] = {};
HookAdmission g_attachment_admission;
HookAdmission g_lean_admission;
std::atomic<uint64_t> g_hook_entries{0};
std::atomic<uint64_t> g_count[kHookCount];
bool g_omitted[kHookCount] = {};
bool g_skipped[kHookCount] = {};  // conditional hooks left out by configuration (not omitted)
// When the size-override hook is planned, adoption restores the registry's logical texture size.
bool g_size_override_hooked = false;
// PM1: all twelve multimesh hooks are planned (hooks_plan), so canvas_item_add_multimesh records
// /11's add_multimesh command (multimesh_hooks_planned()).
bool g_multimesh_hooked = false;
// PM1 (`mm-hook-census`): per hook id, the multimesh calls the mirror saw, accepted and changed.
#if SCENEWIRE_DEV_PATHS
std::atomic<uint64_t> g_mm_seen[kHookCount];
std::atomic<uint64_t> g_mm_accepted[kHookCount];
std::atomic<uint64_t> g_mm_changed[kHookCount];
#endif
// The full particles hook family is required to record add_particles commands.
bool g_particles_hooked = false;
#if SCENEWIRE_DEV_PATHS
std::atomic<uint64_t> g_pt_seen[kHookCount];
std::atomic<uint64_t> g_pt_accepted[kHookCount];
std::atomic<uint64_t> g_pt_changed[kHookCount];
#endif
std::vector<std::string> g_planned_names;
std::vector<std::string> g_omitted_names;
std::atomic<bool> g_viewports_live{false};
bool g_viewport_no_adjacency = false;
int g_canvas2d = 0;

std::atomic<uint64_t> g_frame{1};
// VS5: hooks_set_log_frame's override of the hook log's main-thread frame (0: none).
std::atomic<uint64_t> g_log_frame{0};

// VS2 "Hooks layer adjacency": every hooked call on this thread, in order (bump() is the first
// thing each counted thunk does).
constinit thread_local uint64_t t_hook_seq GRC_INITIAL_EXEC_TLS = 0;

// P3-TM: the session carries the host's shader time (render-stream/10), so the D11 scan does not
// type TIME as a reason (hooks_set_shader_time_carried).
std::atomic<bool> g_shader_time_carried{false};

std::mutex g_mutex;

// GRC_VALIDATION_LOG. Off (the default) skips the validation
// logs: log_entry and the entries its callers build for it, the geometry pre-copies, the direct
// g_mutex sites below (rects, polygons, texture creates and updates) and the image facts read for
// them. They fill counters.json `captured`; validation runners set `on` and assert
// counters.json `validation_log`. Functional state the arm uses (g_mesh_buffers, registry paths)
// is not gated. Set once at SCENE initialisation, before the vtable is patched.
#if SCENEWIRE_DEV_PATHS
bool g_validation_logs = false;
#endif

std::vector<RectCapture> g_rects;
std::vector<PolygonCapture> g_polygons;
std::vector<ImageCapture> g_creates;
std::vector<ImageCapture> g_updates;

Log<GeometryEntry> g_triangle_arrays;
Log<GeometryEntry> g_primitives;
Log<GeometryEntry> g_polylines;
Log<PodEntry<NinePatchKey>> g_nine_patches;
Log<PodEntry<LineKey>> g_lines;
Log<PodEntry<CircleKey>> g_circles;
Log<PodEntry<ItemTransformKey>> g_add_set_transforms;
Log<PodEntry<ItemTransformKey>> g_set_transforms;
Log<PodEntry<ItemColorKey>> g_set_modulates;
Log<PodEntry<AddMeshKey>> g_add_meshes;
Log<PodEntry<RidTripleKey>> g_add_multimeshes;
Log<PodEntry<RidTripleKey>> g_canvas_item_creates;
Log<PodEntry<RidTripleKey>> g_canvas_item_clears;
Log<PodEntry<RidTripleKey>> g_set_materials;
Log<PodEntry<RidTripleKey>> g_mesh_creates;
Log<PodEntry<MeshSurfaceKey>> g_mesh_surfaces;
Log<PodEntry<RegionKey>> g_vertex_regions;
Log<PodEntry<RegionKey>> g_attribute_regions;
Log<PodEntry<RidTripleKey>> g_mesh_clears;
Log<PodEntry<MeshAabbKey>> g_mesh_aabbs;
Log<PodEntry<RidTripleKey>> g_shader_creates;
Log<PodEntry<RidTripleKey>> g_shader_codes;
Log<PodEntry<RidTripleKey>> g_material_params;
Log<PodEntry<RidTripleKey>> g_frees;
Log<PodEntry<RidTripleKey>> g_viewport_attaches;
Log<PodEntry<ViewportCanvasTransformKey>> g_viewport_canvas_transforms;
Log<PodEntry<RidTripleKey>> g_canvas_creates;
Log<PodEntry<RidTripleKey>> g_set_parents;
Log<PodEntry<ItemValueKey>> g_set_visibles;
Log<PodEntry<ItemValueKey>> g_set_clips;
Log<PodEntry<ItemCustomRectKey>> g_set_custom_rects;
Log<PodEntry<ItemColorKey>> g_set_self_modulates;
Log<PodEntry<ItemValueKey>> g_set_visibility_layers;
Log<PodEntry<ItemValueKey>> g_set_z_indices;
Log<PodEntry<ItemValueKey>> g_set_draw_indices;
Log<PodEntry<ItemValueKey>> g_set_z_as_relatives;
Log<PodEntry<ItemValueKey>> g_set_draw_behinds;
// calibrator 5
Log<PodEntry<TextureRectKey>> g_texture_rects{{}, 0, kMaxTextureRectEntries, {}};
Log<PodEntry<TextureRectRegionKey>> g_texture_rect_regions{{}, 0, kMaxTextureRectEntries, {}};
Log<PodEntry<MsdfRectKey>> g_msdf_rects{{}, 0, kMaxTextureRectEntries, {}};
Log<PodEntry<RidTripleKey>> g_placeholder_creates;
Log<PodEntry<RidTripleKey>> g_texture_replaces;
Log<PodEntry<ItemValueKey>> g_viewport_texture_filters;
Log<PodEntry<ItemValueKey>> g_viewport_texture_repeats;
Log<PodEntry<RidTripleKey>> g_canvas_texture_creates;
Log<PodEntry<ChannelKey>> g_canvas_texture_channels;
Log<PodEntry<ItemValueKey>> g_canvas_texture_filters;
Log<PodEntry<ItemValueKey>> g_canvas_texture_repeats;
Log<PodEntry<ItemValueKey>> g_item_texture_filters;
Log<PodEntry<ItemValueKey>> g_item_texture_repeats;
Log<PodEntry<LcdRectKey>> g_lcd_rects;
// calibrator 6
Log<PodEntry<ItemValueKey>> g_clip_ignores;
// calibrator 7
Log<PodEntry<RidTripleKey>> g_mesh_create_from_surfaces_calls;
Log<PodEntry<RegionKey>> g_skin_regions, g_index_regions;
Log<PodEntry<ItemValueKey>> g_mesh_surface_removes;
Log<GeometryEntry> g_multilines;
Log<PodEntry<RidTripleKey>> g_add_particles;
Log<PodEntry<AnimationSliceKey>> g_animation_slices;
Log<PodEntry<RidTripleKey>> g_attach_skeletons;
// calibrator 8
Log<PodEntry<RidTripleKey>> g_shader_create_calls;
Log<PodEntry<ShaderDefaultTextureKey>> g_shader_default_textures;
Log<PodEntry<RidTripleKey>> g_material_create_calls;
Log<PodEntry<MaterialShaderKey>> g_material_create_from_shader_calls;
Log<PodEntry<RidTripleKey>> g_material_set_shaders;
Log<PodEntry<ItemColorKey>> g_canvas_set_modulates;
Log<PodEntry<ItemValueKey>> g_set_use_parent_materials;
Log<PodEntry<RidTripleKey>> g_set_instance_shader_parameters;
Log<PodEntry<RidTripleKey>> g_canvas_light_attaches;
// calibrator 9
Log<PodEntry<RidTripleKey>> g_viewport_remove_canvases;
Log<PodEntry<ViewportTransformKey>> g_viewport_global_canvas_transforms;
Log<PodEntry<CanvasStackingKey>> g_canvas_stackings;
Log<PodEntry<CanvasItemMirroringKey>> g_canvas_item_mirrorings;
Log<PodEntry<CanvasItemRepeatKey>> g_canvas_item_repeats;
Log<PodEntry<CanvasParentKey>> g_canvas_set_parents;

ImageBinds g_image_binds;

ResourcePolicy g_resource_policy;
std::thread::id g_main_thread;
// G8kw (rs_texture_worker.h): GRC_TEXTURE_WORKERS's worker count (0: sync, the default) and
// GRC_TEXTURE_WORKER_MIN_BYTES, set at arm and cleared at stream finish by the main thread while
// loader threads may be inside a texture hook, hence atomics.
std::atomic<int> g_texture_workers{0};
std::atomic<uint64_t> g_texture_worker_min_bytes{0};

// The mirror and the hook log assign texture ids independently, each under its own lock, from
// the same sequence of identity calls. Loader threads create textures too, so
// every texture identity tap holds this lock across both calls: the two see the calls in one
// order and assign the same ids (`texture-versions-current` compares them).
// Writes retain their identity ordering; lifetime is protected by OffmainGuard, which also
// covers adoption reads before this lock is taken. Main never waits on this lock at Release.
std::mutex g_texture_order;
// LS3 test-only (GRC_TEST_INFLIGHT_DELAY_MS): an off-main texture create sleeps this long between
// its streaming() re-check and its mirror write, so a disarm deterministically meets a write in
// flight. 0 (the default): one relaxed load on that path only.
std::atomic<uint32_t> g_test_inflight_delay_ms{0};
std::atomic<uint32_t> g_test_materialize_delay_ms{0};
// Only the delay probe uses this gate. A skipped wait must be observable without dereferencing
// an arm that the negative test deliberately released. The release generation is per load.
std::mutex g_test_reader_mutex;
uint64_t g_test_released_generation = 0;
#if SCENEWIRE_DEV_PATHS
std::map<uint64_t, uint64_t> g_test_readers_after_release;
#endif

rs::RidMap<std::vector<MeshSurfaceBuffer>> g_mesh_buffers;  // guarded by g_mutex
// region updates the hook re-encoded and re-hashed for its own log
// line (only while resources.jsonl is open; counters.json mesh_region_rehashes).
std::atomic<uint64_t> g_mesh_region_rehashes{0};

// the capture's own temporary objects. While a thread is inside
// hooks_internal_begin/end, shader_create_from_code hands the code it receives to the caller
// (rs_adopt.cpp's temporary Shader) and returns a real empty shader without compiling it,
// instead of sending the code to the server, mirror or hook log. Every other
// shader and free call passes straight to the engine: none of them is the game's.
constinit thread_local bool t_internal = false;
// Capture is dlopen'd: avoid __tls_get_addr per hook using a few bytes of glibc's static TLS surplus.
constinit thread_local bool t_offmain_standby GRC_INITIAL_EXEC_TLS = false;
constinit thread_local bool t_reload_scope GRC_INITIAL_EXEC_TLS = false;
// Only the main thread inside the reload scope reads or writes these temporary RIDs.
uint64_t g_reload_temps[4] = {};
std::size_t g_reload_temp_count = 0;
uint64_t g_reload_creates = 0;
uint64_t g_reload_frees = 0;
uint64_t g_reload_extra = 0;
constinit thread_local unsigned t_test_counted_depth GRC_INITIAL_EXEC_TLS = 0;
std::atomic<uint64_t> g_test_uncounted_accesses{0};
std::atomic<uint64_t> g_test_held_free{0};
std::atomic<uint32_t> g_test_admission_delay_ms{0};
bool g_test_hot_view_off = false;
bool g_test_admission_probe = false;

std::atomic<std::uint64_t> g_internal_any{0};

constinit thread_local std::string *t_internal_code = nullptr;
constinit thread_local uint64_t *t_internal_rid = nullptr;

// PM7: the plain-Array material parameters the hooks saw (counters.json captured.array_params):
// per parameter name, per "<element types> x<size> -> <packed form or param-type>", the calls.
std::mutex g_array_params_mutex;
std::map<std::string, std::map<std::string, uint64_t>> g_array_params;

std::mutex g_cache_mutex;
std::map<uint64_t, CacheNote> g_cache_notes;
std::vector<std::pair<uint64_t, std::string>> g_set_path_calls;

std::vector<uint64_t> g_cache_pending;  // ids whose job was not done when last looked at

// The hook records paths in the registry in standby too. Decoded evidence notes are kept only
// under GRC_TEXTURE_CACHE_DIR.
bool g_path_hook_records = false;

// Back-buffer hooks pass the call through first, then set the item's mirror state as the
// engine does (renderer_canvas_cull.cpp:1871-1886, :2015-2033). A canvas group
// mode outside 0-3 cannot come from scene code (canvas_item.cpp:1690); it passes through, leaves
// the mirror unchanged and is counted in counters.json `captured.canvas_group_mode_invalid`.

std::atomic<uint64_t> g_canvas_group_mode_invalid{0};

// Calls with a value the 4.7.2 signatures add that the wire does not carry: counters.json
// `captured.viewport_view_count_other` and `captured.particle_residual_nonzero`.
std::atomic<uint64_t> g_viewport_view_count_other{0};
std::atomic<uint64_t> g_particle_residual_nonzero{0};

constinit thread_local PendingViewportTexture t_vp_pending GRC_INITIAL_EXEC_TLS;

// VS2 (D9): which scenario each 3D instance is in, kept while viewports are live, standby
// included, so an arm can tell whether a pre-arm viewport's world holds 3D content. A headless
// host cannot answer that from the server (instances_cull_aabb reads AABBs only a draw updates).
std::mutex g_scenario_mutex;
std::unordered_map<uint64_t, uint64_t> g_instance_scenario;    // instance -> scenario
std::unordered_map<uint64_t, uint32_t> g_scenario_instances;   // scenario -> instance count

const HookSpec kSpecs[] = {
    {kAddRect, "canvas_item_add_rect", thunk_ptr<kAddRect>()},
    {kAddTextureRect, "canvas_item_add_texture_rect", thunk_ptr<kAddTextureRect>()},
    {kAddTextureRectRegion, "canvas_item_add_texture_rect_region", thunk_ptr<kAddTextureRectRegion>()},
    {kAddMsdfTextureRectRegion, "canvas_item_add_msdf_texture_rect_region", thunk_ptr<kAddMsdfTextureRectRegion>()},
    {kAddPolygon, "canvas_item_add_polygon", thunk_ptr<kAddPolygon>()},
    {kTexture2dCreate, "texture_2d_create", thunk_ptr<kTexture2dCreate>()},
    {kTexture2dUpdate, "texture_2d_update", thunk_ptr<kTexture2dUpdate>()},
    {kFree, "free", thunk_ptr<kFree>()},
    {kAddTriangleArray, "canvas_item_add_triangle_array", thunk_ptr<kAddTriangleArray>()},
    {kAddMesh, "canvas_item_add_mesh", thunk_ptr<kAddMesh>()},
    {kAddMultimesh, "canvas_item_add_multimesh", thunk_ptr<kAddMultimesh>()},
    {kAddNinePatch, "canvas_item_add_nine_patch", thunk_ptr<kAddNinePatch>()},
    {kAddPrimitive, "canvas_item_add_primitive", thunk_ptr<kAddPrimitive>()},
    {kAddLine, "canvas_item_add_line", thunk_ptr<kAddLine>()},
    {kAddPolyline, "canvas_item_add_polyline", thunk_ptr<kAddPolyline>()},
    {kAddCircle, "canvas_item_add_circle", thunk_ptr<kAddCircle>()},
    {kAddSetTransform, "canvas_item_add_set_transform", thunk_ptr<kAddSetTransform>()},
    {kSetTransform, "canvas_item_set_transform", thunk_ptr<kSetTransform>()},
    {kSetModulate, "canvas_item_set_modulate", thunk_ptr<kSetModulate>()},
    {kCanvasItemCreate, "canvas_item_create", thunk_ptr<kCanvasItemCreate>()},
    {kCanvasItemClear, "canvas_item_clear", thunk_ptr<kCanvasItemClear>()},
    {kSetMaterial, "canvas_item_set_material", thunk_ptr<kSetMaterial>()},
    {kMeshCreate, "mesh_create", thunk_ptr<kMeshCreate>()},
    {kMeshAddSurface, "mesh_add_surface", thunk_ptr<kMeshAddSurface>()},
    {kMeshUpdateVertexRegion, "mesh_surface_update_vertex_region", thunk_ptr<kMeshUpdateVertexRegion>()},
    {kMeshUpdateAttributeRegion, "mesh_surface_update_attribute_region", thunk_ptr<kMeshUpdateAttributeRegion>()},
    {kMeshClear, "mesh_clear", thunk_ptr<kMeshClear>()},
    {kMeshSetCustomAabb, "mesh_set_custom_aabb", thunk_ptr<kMeshSetCustomAabb>()},
    {kShaderCreateFromCode, "shader_create_from_code", thunk_ptr<kShaderCreateFromCode>()},
    {kShaderSetCode, "shader_set_code", thunk_ptr<kShaderSetCode>()},
    {kMaterialSetParam, "material_set_param", thunk_ptr<kMaterialSetParam>()},
    {kViewportAttachCanvas, "viewport_attach_canvas", thunk_ptr<kViewportAttachCanvas>()},
    {kViewportSetCanvasTransform, "viewport_set_canvas_transform", thunk_ptr<kViewportSetCanvasTransform>()},
    {kCanvasCreate, "canvas_create", thunk_ptr<kCanvasCreate>()},
    {kSetParent, "canvas_item_set_parent", thunk_ptr<kSetParent>()},
    {kSetVisible, "canvas_item_set_visible", thunk_ptr<kSetVisible>()},
    {kSetClip, "canvas_item_set_clip", thunk_ptr<kSetClip>()},
    {kSetCustomRect, "canvas_item_set_custom_rect", thunk_ptr<kSetCustomRect>()},
    {kSetSelfModulate, "canvas_item_set_self_modulate", thunk_ptr<kSetSelfModulate>()},
    {kSetVisibilityLayer, "canvas_item_set_visibility_layer", thunk_ptr<kSetVisibilityLayer>()},
    {kSetZIndex, "canvas_item_set_z_index", thunk_ptr<kSetZIndex>()},
    {kSetDrawIndex, "canvas_item_set_draw_index", thunk_ptr<kSetDrawIndex>()},
    {kSetZAsRelative, "canvas_item_set_z_as_relative_to_parent", thunk_ptr<kSetZAsRelative>()},
    {kSetDrawBehindParent, "canvas_item_set_draw_behind_parent", thunk_ptr<kSetDrawBehindParent>()},
    {kTexture2dPlaceholderCreate, "texture_2d_placeholder_create", thunk_ptr<kTexture2dPlaceholderCreate>()},
    {kTextureReplace, "texture_replace", thunk_ptr<kTextureReplace>()},
    {kViewportSetDefaultTextureFilter, "viewport_set_default_canvas_item_texture_filter", thunk_ptr<kViewportSetDefaultTextureFilter>()},
    {kViewportSetDefaultTextureRepeat, "viewport_set_default_canvas_item_texture_repeat", thunk_ptr<kViewportSetDefaultTextureRepeat>()},
    {kCanvasTextureCreate, "canvas_texture_create", thunk_ptr<kCanvasTextureCreate>()},
    {kCanvasTextureSetShadingParameters, "canvas_texture_set_shading_parameters", thunk_ptr<kCanvasTextureSetShadingParameters>()},
    {kCanvasTextureSetChannel, "canvas_texture_set_channel", thunk_ptr<kCanvasTextureSetChannel>()},
    {kCanvasTextureSetTextureFilter, "canvas_texture_set_texture_filter", thunk_ptr<kCanvasTextureSetTextureFilter>()},
    {kCanvasTextureSetTextureRepeat, "canvas_texture_set_texture_repeat", thunk_ptr<kCanvasTextureSetTextureRepeat>()},
    {kSetDefaultTextureFilter, "canvas_item_set_default_texture_filter", thunk_ptr<kSetDefaultTextureFilter>()},
    {kSetDefaultTextureRepeat, "canvas_item_set_default_texture_repeat", thunk_ptr<kSetDefaultTextureRepeat>()},
    {kAddLcdTextureRectRegion, "canvas_item_add_lcd_texture_rect_region", thunk_ptr<kAddLcdTextureRectRegion>()},
    {kAddClipIgnore, "canvas_item_add_clip_ignore", thunk_ptr<kAddClipIgnore>()},
    {kMeshCreateFromSurfaces, "mesh_create_from_surfaces", thunk_ptr<kMeshCreateFromSurfaces>()},
    {kMeshUpdateSkinRegion, "mesh_surface_update_skin_region", thunk_ptr<kMeshUpdateSkinRegion>()},
    {kMeshUpdateIndexRegion, "mesh_surface_update_index_region", thunk_ptr<kMeshUpdateIndexRegion>()},
    {kMeshSurfaceRemove, "mesh_surface_remove", thunk_ptr<kMeshSurfaceRemove>()},
    {kAddMultiline, "canvas_item_add_multiline", thunk_ptr<kAddMultiline>()},
    {kAddParticles, "canvas_item_add_particles", thunk_ptr<kAddParticles>()},
    {kAddAnimationSlice, "canvas_item_add_animation_slice", thunk_ptr<kAddAnimationSlice>()},
    {kAttachSkeleton, "canvas_item_attach_skeleton", thunk_ptr<kAttachSkeleton>()},
    {kShaderCreate, "shader_create", thunk_ptr<kShaderCreate>()},
    {kShaderSetDefaultTextureParameter, "shader_set_default_texture_parameter", thunk_ptr<kShaderSetDefaultTextureParameter>()},
    {kMaterialCreate, "material_create", thunk_ptr<kMaterialCreate>()},
    {kMaterialCreateFromShader, "material_create_from_shader", thunk_ptr<kMaterialCreateFromShader>()},
    {kMaterialSetNextPass, "material_set_next_pass", thunk_ptr<kMaterialSetNextPass>()},
    {kMaterialSetRenderPriority, "material_set_render_priority", thunk_ptr<kMaterialSetRenderPriority>()},
    {kMaterialSetShader, "material_set_shader", thunk_ptr<kMaterialSetShader>()},
    {kSetCanvasModulate, "canvas_set_modulate", thunk_ptr<kSetCanvasModulate>()},
    {kSetUseParentMaterial, "canvas_item_set_use_parent_material", thunk_ptr<kSetUseParentMaterial>()},
    {kSetInstanceShaderParameter, "canvas_item_set_instance_shader_parameter", thunk_ptr<kSetInstanceShaderParameter>()},
    {kCanvasLightAttachToCanvas, "canvas_light_attach_to_canvas", thunk_ptr<kCanvasLightAttachToCanvas>()},
    {kViewportRemoveCanvas, "viewport_remove_canvas", thunk_ptr<kViewportRemoveCanvas>()},
    {kViewportSetGlobalCanvasTransform, "viewport_set_global_canvas_transform", thunk_ptr<kViewportSetGlobalCanvasTransform>()},
    {kViewportSetCanvasStacking, "viewport_set_canvas_stacking", thunk_ptr<kViewportSetCanvasStacking>()},
    {kCanvasSetItemMirroring, "canvas_set_item_mirroring", thunk_ptr<kCanvasSetItemMirroring>()},
    {kCanvasSetItemRepeat, "canvas_set_item_repeat", thunk_ptr<kCanvasSetItemRepeat>()},
    {kCanvasSetParent, "canvas_set_parent", thunk_ptr<kCanvasSetParent>()},
    {kTextureSetPath, "texture_set_path", thunk_ptr<kTextureSetPath>()},
    {kSetCopyToBackbuffer, "canvas_item_set_copy_to_backbuffer", thunk_ptr<kSetCopyToBackbuffer>()},
    {kSetCanvasGroupMode, "canvas_item_set_canvas_group_mode", thunk_ptr<kSetCanvasGroupMode>()},
    {kDraw, "draw", thunk_ptr<kDraw>()},
    {kMultimeshCreate, "multimesh_create", thunk_ptr<kMultimeshCreate>()},
    {kMultimeshAllocateData, "multimesh_allocate_data", thunk_ptr<kMultimeshAllocateData>()},
    {kMultimeshSetMesh, "multimesh_set_mesh", thunk_ptr<kMultimeshSetMesh>()},
    {kMultimeshInstanceSetTransform, "multimesh_instance_set_transform", thunk_ptr<kMultimeshInstanceSetTransform>()},
    {kMultimeshInstanceSetTransform2d, "multimesh_instance_set_transform_2d", thunk_ptr<kMultimeshInstanceSetTransform2d>()},
    {kMultimeshInstanceSetColor, "multimesh_instance_set_color", thunk_ptr<kMultimeshInstanceSetColor>()},
    {kMultimeshInstanceSetCustomData, "multimesh_instance_set_custom_data", thunk_ptr<kMultimeshInstanceSetCustomData>()},
    {kMultimeshSetCustomAabb, "multimesh_set_custom_aabb", thunk_ptr<kMultimeshSetCustomAabb>()},
    {kMultimeshSetBuffer, "multimesh_set_buffer", thunk_ptr<kMultimeshSetBuffer>()},
    {kMultimeshSetBufferInterpolated, "multimesh_set_buffer_interpolated", thunk_ptr<kMultimeshSetBufferInterpolated>()},
    {kMultimeshSetPhysicsInterpolated, "multimesh_set_physics_interpolated", thunk_ptr<kMultimeshSetPhysicsInterpolated>()},
    {kMultimeshSetVisibleInstances, "multimesh_set_visible_instances", thunk_ptr<kMultimeshSetVisibleInstances>()},
    {kParticlesCreate, "particles_create", thunk_ptr<kParticlesCreate>()},
    {kParticlesSetMode, "particles_set_mode", thunk_ptr<kParticlesSetMode>()},
    {kParticlesSetEmitting, "particles_set_emitting", thunk_ptr<kParticlesSetEmitting>()},
    {kParticlesSetAmount, "particles_set_amount", thunk_ptr<kParticlesSetAmount>()},
    {kParticlesSetAmountRatio, "particles_set_amount_ratio", thunk_ptr<kParticlesSetAmountRatio>()},
    {kParticlesSetLifetime, "particles_set_lifetime", thunk_ptr<kParticlesSetLifetime>()},
    {kParticlesSetOneShot, "particles_set_one_shot", thunk_ptr<kParticlesSetOneShot>()},
    {kParticlesSetPreProcessTime, "particles_set_pre_process_time", thunk_ptr<kParticlesSetPreProcessTime>()},
    {kParticlesRequestProcessTime, "particles_request_process_time", thunk_ptr<kParticlesRequestProcessTime>()},
    {kParticlesSetExplosivenessRatio, "particles_set_explosiveness_ratio", thunk_ptr<kParticlesSetExplosivenessRatio>()},
    {kParticlesSetRandomnessRatio, "particles_set_randomness_ratio", thunk_ptr<kParticlesSetRandomnessRatio>()},
    {kParticlesSetCustomAabb, "particles_set_custom_aabb", thunk_ptr<kParticlesSetCustomAabb>()},
    {kParticlesSetSpeedScale, "particles_set_speed_scale", thunk_ptr<kParticlesSetSpeedScale>()},
    {kParticlesSetUseLocalCoordinates, "particles_set_use_local_coordinates", thunk_ptr<kParticlesSetUseLocalCoordinates>()},
    {kParticlesSetProcessMaterial, "particles_set_process_material", thunk_ptr<kParticlesSetProcessMaterial>()},
    {kParticlesSetFixedFps, "particles_set_fixed_fps", thunk_ptr<kParticlesSetFixedFps>()},
    {kParticlesSetInterpolate, "particles_set_interpolate", thunk_ptr<kParticlesSetInterpolate>()},
    {kParticlesSetFractionalDelta, "particles_set_fractional_delta", thunk_ptr<kParticlesSetFractionalDelta>()},
    {kParticlesSetCollisionBaseSize, "particles_set_collision_base_size", thunk_ptr<kParticlesSetCollisionBaseSize>()},
    {kParticlesSetSeed, "particles_set_seed", thunk_ptr<kParticlesSetSeed>()},
    {kParticlesSetTransformAlign, "particles_set_transform_align", thunk_ptr<kParticlesSetTransformAlign>()},
    {kParticlesSetTrails, "particles_set_trails", thunk_ptr<kParticlesSetTrails>()},
    {kParticlesSetTrailBindPoses, "particles_set_trail_bind_poses", thunk_ptr<kParticlesSetTrailBindPoses>()},
    {kParticlesRequestProcess, "particles_request_process", thunk_ptr<kParticlesRequestProcess>()},
    {kParticlesRestart, "particles_restart", thunk_ptr<kParticlesRestart>()},
    {kParticlesSetSubemitter, "particles_set_subemitter", thunk_ptr<kParticlesSetSubemitter>()},
    {kParticlesEmit, "particles_emit", thunk_ptr<kParticlesEmit>()},
    {kParticlesSetDrawOrder, "particles_set_draw_order", thunk_ptr<kParticlesSetDrawOrder>()},
    {kParticlesSetDrawPasses, "particles_set_draw_passes", thunk_ptr<kParticlesSetDrawPasses>()},
    {kParticlesSetDrawPassMesh, "particles_set_draw_pass_mesh", thunk_ptr<kParticlesSetDrawPassMesh>()},
    {kParticlesSetEmissionTransform, "particles_set_emission_transform", thunk_ptr<kParticlesSetEmissionTransform>()},
    {kParticlesSetEmitterVelocity, "particles_set_emitter_velocity", thunk_ptr<kParticlesSetEmitterVelocity>()},
    {kParticlesSetInterpToEnd, "particles_set_interp_to_end", thunk_ptr<kParticlesSetInterpToEnd>()},
    {kSetUseIdentityTransform, "canvas_item_set_use_identity_transform", thunk_ptr<kSetUseIdentityTransform>()},
    {kTextureSetSizeOverride, "texture_set_size_override", thunk_ptr<kTextureSetSizeOverride>()},
    {kTextureProxyCreate, "texture_proxy_create", thunk_ptr<kTextureProxyCreate>()},
    {kTextureProxyUpdate, "texture_proxy_update", thunk_ptr<kTextureProxyUpdate>()},
    {kViewportCreate, "viewport_create", thunk_ptr<kViewportCreate>()},
    {kViewportSetSize, "viewport_set_size", thunk_ptr<kViewportSetSize>()},
    {kViewportSetActive, "viewport_set_active", thunk_ptr<kViewportSetActive>()},
    {kViewportSetParentViewport, "viewport_set_parent_viewport", thunk_ptr<kViewportSetParentViewport>()},
    {kViewportSetCanvasCullMask, "viewport_set_canvas_cull_mask", thunk_ptr<kViewportSetCanvasCullMask>()},
    {kViewportSetUpdateMode, "viewport_set_update_mode", thunk_ptr<kViewportSetUpdateMode>()},
    {kViewportSetClearMode, "viewport_set_clear_mode", thunk_ptr<kViewportSetClearMode>()},
    {kViewportGetTexture, "viewport_get_texture", thunk_ptr<kViewportGetTexture>()},
    {kViewportSetDisable3d, "viewport_set_disable_3d", thunk_ptr<kViewportSetDisable3d>()},
    {kViewportSetDisable2d, "viewport_set_disable_2d", thunk_ptr<kViewportSetDisable2d>()},
    {kViewportAttachCamera, "viewport_attach_camera", thunk_ptr<kViewportAttachCamera>()},
    {kViewportSetScenario, "viewport_set_scenario", thunk_ptr<kViewportSetScenario>()},
    {kViewportSetTransparentBackground, "viewport_set_transparent_background", thunk_ptr<kViewportSetTransparentBackground>()},
    {kViewportSetUseHdr2d, "viewport_set_use_hdr_2d", thunk_ptr<kViewportSetUseHdr2d>()},
    {kViewportSetSnap2dTransformsToPixel, "viewport_set_snap_2d_transforms_to_pixel", thunk_ptr<kViewportSetSnap2dTransformsToPixel>()},
    {kViewportSetSnap2dVerticesToPixel, "viewport_set_snap_2d_vertices_to_pixel", thunk_ptr<kViewportSetSnap2dVerticesToPixel>()},
    {kViewportSetMsaa2d, "viewport_set_msaa_2d", thunk_ptr<kViewportSetMsaa2d>()},
    {kInstanceSetScenario, "instance_set_scenario", thunk_ptr<kInstanceSetScenario>()},
    {kGlobalShaderParameterAdd, "global_shader_parameter_add", thunk_ptr<kGlobalShaderParameterAdd>()},
    {kGlobalShaderParameterRemove, "global_shader_parameter_remove", thunk_ptr<kGlobalShaderParameterRemove>()},
    {kGlobalShaderParameterSet, "global_shader_parameter_set", thunk_ptr<kGlobalShaderParameterSet>()},
    {kGlobalShaderParameterSetOverride, "global_shader_parameter_set_override", thunk_ptr<kGlobalShaderParameterSetOverride>()},
    {kSync, "sync", thunk_ptr<kSync>()},
    {kSkeletonCreate, "skeleton_create", thunk_ptr<kSkeletonCreate>()},
    {kSkeletonAllocate, "skeleton_allocate_data", thunk_ptr<kSkeletonAllocate>()},
    {kSkeletonBone, "skeleton_bone_set_transform_2d", thunk_ptr<kSkeletonBone>()},
    {kSkeletonBase, "skeleton_set_base_transform_2d", thunk_ptr<kSkeletonBase>()},
    {kSkeletonBatch, "skeleton_set_bone_transforms_2d", thunk_ptr<kSkeletonBatch>()},
    {kLightCreate, "canvas_light_create", thunk_ptr<kLightCreate>()},
    {kLightMode, "canvas_light_set_mode", thunk_ptr<kLightMode>()},
    {kLightEnabled, "canvas_light_set_enabled", thunk_ptr<kLightEnabled>()},
    {kLightScale, "canvas_light_set_texture_scale", thunk_ptr<kLightScale>()},
    {kLightTransform, "canvas_light_set_transform", thunk_ptr<kLightTransform>()},
    {kLightTexture, "canvas_light_set_texture", thunk_ptr<kLightTexture>()},
    {kLightOffset, "canvas_light_set_texture_offset", thunk_ptr<kLightOffset>()},
    {kLightColor, "canvas_light_set_color", thunk_ptr<kLightColor>()},
    {kLightHeight, "canvas_light_set_height", thunk_ptr<kLightHeight>()},
    {kLightEnergy, "canvas_light_set_energy", thunk_ptr<kLightEnergy>()},
    {kLightZRange, "canvas_light_set_z_range", thunk_ptr<kLightZRange>()},
    {kLightLayerRange, "canvas_light_set_layer_range", thunk_ptr<kLightLayerRange>()},
    {kLightItemMask, "canvas_light_set_item_cull_mask", thunk_ptr<kLightItemMask>()},
    {kLightBlend, "canvas_light_set_blend_mode", thunk_ptr<kLightBlend>()},
    {kLightShadow, "canvas_light_set_shadow_enabled", thunk_ptr<kLightShadow>()},
    {kItemLightMask, "canvas_item_set_light_mask", thunk_ptr<kItemLightMask>()},
};
}  // namespace hooks_impl

namespace {

static_assert(sizeof(kSpecs) / sizeof(kSpecs[0]) == kHookCount, "one spec per hook id");
}  // namespace

}  // namespace grc

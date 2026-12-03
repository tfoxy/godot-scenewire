#include "rs_platform.h"
#include "rs_adopt.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <map>
#include <memory>
#include <set>
#include <chrono>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <unordered_set>

#include "abi.h"
#include "hooks.h"
#include "iface.h"
#include "rs_evict.h"
#include "rs_item_meta.h"
#include "rs_mirror.h"
#include "rs_registry.h"
#include "rs_canvas_texture_resolver.h"
#include "rs_texture_release.h"
#include "rs_rid_map.h"
#include "rs_shader_payload.h"
#include "rs_texture_payload.h"
#include "rs_variant.h"

namespace grc {
namespace rs {

#ifdef GRC_ADOPT_TEST
// Exercise storage resolution and staging together without an attached engine.
bool adopt_test_readback_requires_2d();
bool adopt_test_canvas_texture_resolve(std::uint64_t rid, CanvasTextureChannels *out);
void adopt_test_canvas_texture_forget(std::uint64_t rid);
#endif

namespace {

// ------------------------------------------------------------------ the engine-free application

bool same_xform(const rs2::Xform &a, const rs2::Xform &b) { return a == b; }
bool same_color(const rs2::Color4 &a, const rs2::Color4 &b) { return a == b; }

// One adopted item through the mirror's own setters: the calls CanvasItem's
// NOTIFICATION_ENTER_TREE makes (canvas_item.cpp:237-289 set_parent and visibility layer, :354
// visible, :357-358 filter and repeat), the deferred update_draw_order of a child item (:444 draw
// index = get_index()), and each setter whose value differs from the RenderingServer default, as a
// setter only calls the server on a change. Shared by apply_adopt_plan and the node_added adoption.
void apply_adopted_item(Mirror &mirror, const AdoptedItem &item, AdoptSabotage sabotage,
                        std::uint64_t frame, AdoptStats *stats) {
  mirror.adopt_item(item.rid, frame);
  mirror.set_parent(item.rid, item.parent, frame);
  mirror.set_visibility_layer(item.rid, item.visibility_layer, frame);
  mirror.set_visible(item.rid, item.visible, frame);
  mirror.set_texture_filter(item.rid, item.texture_filter, frame);
  mirror.set_texture_repeat(item.rid, item.texture_repeat, frame);
  if (!item.group_member) {
    mirror.set_draw_index(item.rid, item.child_index, frame);
  }
  if (sabotage != AdoptSabotage::SkipState) {
    if (!same_xform(item.xform, rs2::kIdentityXform)) {
      mirror.set_transform(item.rid, item.xform, frame);
    }
    if (!same_color(item.modulate, rs2::kWhite)) {
      mirror.set_modulate(item.rid, item.modulate, frame);
    }
    if (!same_color(item.self_modulate, rs2::kWhite)) {
      mirror.set_self_modulate(item.rid, item.self_modulate, frame);
    }
  }
  if (item.z_index != 0) {
    mirror.set_z_index(item.rid, item.z_index, frame);
  }
  if (!item.z_relative) {
    mirror.set_z_relative(item.rid, false, frame);
  }
  if (item.behind) {
    mirror.set_behind(item.rid, true, frame);
  }
  if (item.material != 0) {
    mirror.set_material(item.rid, item.material, frame);
    ++stats->materials;
  }
  if (item.use_parent_material) {
    mirror.set_use_parent_material(item.rid, true, frame);
  }
  // CG1: the back-buffer state a node set through its setters (render-stream-10.md "Capture").
  if (item.canvas_group_mode != 0) {
    mirror.set_canvas_group_mode(item.rid, item.canvas_group_mode, item.clear_margin,
                                 item.fit_empty, item.fit_margin, item.blur_mipmaps, frame);
    ++stats->canvas_groups;
  }
  if (item.copy_to_backbuffer) {
    mirror.set_copy_to_backbuffer(item.rid, true, item.copy_rect, frame);
    ++stats->backbuffer_copies;
  }
  if (item.use_identity_transform) {
    mirror.set_use_identity_transform(item.rid, true, frame);
    ++stats->identity_transforms;
  }
  if (item.light) {
    mirror.canvas_light_attach_to_canvas(0, item.light_canvas, frame);
    ++stats->lights;
  }
  if (item.mirroring) {
    mirror.canvas_set_item_mirroring(item.parent, item.rid, item.mirroring_xy[0],
                                     item.mirroring_xy[1], frame);
  }
  if (item.repeat) {
    mirror.canvas_set_item_repeat(item.rid, item.repeat_xy[0], item.repeat_xy[1],
                                  item.repeat_times, frame);
  }
  ++stats->items;
  if (!item.visible) {
    ++stats->hidden;
  }
  if (item.group_member) {
    ++stats->top_level;
  }
}

// VS2 (Q4): one adopted viewport, as the hooks would have declared it: the viewport entry (its
// default proxy included), then Viewport's NOTIFICATION_ENTER_TREE attach of its World2D canvas
// and that canvas's transform (viewport.cpp:548-550).
// `to_adopt`: the world canvases the plan adopts (an entry's adopt_world_canvas); each is adopted by
// the first viewport applied that names it, whatever the order, then only attached.
void apply_adopted_viewport(Mirror &mirror, const AdoptedSurface &s, std::uint64_t frame,
                            std::set<std::uint64_t> *to_adopt) {
  Mirror::AdoptedViewport v;
  v.rid = s.rid;
  v.parent = s.parent;
  v.active = s.active;
  v.width = s.width;
  v.height = s.height;
  v.transparent = s.transparent;
  v.update_mode = s.update_mode;
  v.clear_mode = s.clear_mode;
  v.disable_2d = s.disable_2d;
  v.disable_3d = s.disable_3d;
  v.renders_3d = s.renders_3d;
  v.scenario = s.scenario;
  v.has_camera = s.has_camera;
  v.hdr_2d = s.hdr_2d;
  v.msaa_2d = s.msaa_2d;
  v.canvas_cull_mask = s.canvas_cull_mask;
  v.default_filter = s.default_filter;
  v.default_repeat = s.default_repeat;
  v.snap_transforms = s.snap_transforms;
  v.snap_vertices = s.snap_vertices;
  v.global_xform = s.global_xform;
  v.default_proxy = s.default_proxy;
  // The process-wide mirror adopts through the hooks, which tap the hook log under the same
  // texture-order lock (log ids stay the mirror's); an engine-free test mirror is driven directly.
  if (&mirror == &mirror_instance()) {
    hooks_adopt_viewport(v, frame);
    if (s.render_target != 0) {
      hooks_adopt_viewport_texture(s.rid, s.render_target, frame);
    }
  } else {
    mirror.adopt_viewport(v, frame);
    if (s.render_target != 0) {
      mirror.viewport_get_texture(s.rid, s.render_target, frame);
    }
  }
  if (s.world_canvas != 0) {
    if (to_adopt->erase(s.world_canvas) != 0) {
      mirror.adopt_canvas(s.world_canvas, frame);
    }
    mirror.viewport_attach_canvas(s.rid, s.world_canvas, frame);
    mirror.viewport_set_canvas_transform(s.rid, s.world_canvas, s.canvas_xform, frame);
  }
}

// Tree order is the plan's order (the walk is pre-order). Children of each viewport are applied
// after it; GRC_VIEWPORT_SABOTAGE=wrong-order reverses each sibling run (parents still first), so
// the mirror's activation order (active_seq) disagrees with Godot's for siblings.
void apply_viewports_in_order(Mirror &mirror, const std::vector<AdoptedSurface> &all,
                              std::uint64_t parent, std::vector<bool> *done, bool reverse,
                              std::uint64_t frame, int depth, std::set<std::uint64_t> *to_adopt) {
  std::vector<std::size_t> run;
  for (std::size_t i = 0; i < all.size(); ++i) {
    if (!(*done)[i] && all[i].parent == parent) {
      run.push_back(i);
    }
  }
  if (reverse) {
    std::reverse(run.begin(), run.end());
  }
  for (std::size_t i : run) {
    if ((*done)[i]) continue;
    (*done)[i] = true;
    apply_adopted_viewport(mirror, all[i], frame, to_adopt);
    if (depth < 64) {
      apply_viewports_in_order(mirror, all, all[i].rid, done, reverse, frame, depth + 1, to_adopt);
    }
  }
}

}  // namespace

void apply_adopt_plan(Mirror &mirror, const AdoptPlan &plan, AdoptSabotage sabotage,
                      std::uint64_t frame, AdoptStats *stats) {
  // VS2 (Q4): viewports before layers and items, so a layer attaching to a surface and a top-level
  // item parenting to a surface's world canvas name known objects. A viewport whose parent is not
  // in the plan hangs off the root (or an unknown viewport); those runs start in plan order.
  if (!plan.viewports.empty()) {
    const char *vs = grc::rs::env("GRC_VIEWPORT_SABOTAGE");
    const bool reverse = vs != nullptr && std::strcmp(vs, "wrong-order") == 0;
    std::vector<bool> done(plan.viewports.size(), false);
    std::set<std::uint64_t> in_plan, to_adopt;
    for (const AdoptedSurface &s : plan.viewports) {
      in_plan.insert(s.rid);
      if (s.adopt_world_canvas && s.world_canvas != 0) to_adopt.insert(s.world_canvas);
    }
    std::vector<std::uint64_t> outer_parents;
    for (const AdoptedSurface &s : plan.viewports) {
      if (in_plan.count(s.parent) == 0 &&
          std::find(outer_parents.begin(), outer_parents.end(), s.parent) == outer_parents.end()) {
        outer_parents.push_back(s.parent);
      }
    }
    for (std::uint64_t parent : outer_parents) {
      apply_viewports_in_order(mirror, plan.viewports, parent, &done, reverse, frame, 0, &to_adopt);
    }
    for (std::size_t i = 0; i < plan.viewports.size(); ++i) {
      if (!done[i]) {  // a parent cycle (impossible from a tree walk): applied in plan order
        done[i] = true;
        apply_adopted_viewport(mirror, plan.viewports[i], frame, &to_adopt);
      }
    }
    stats->viewports_adopted = static_cast<std::uint32_t>(plan.viewports.size());
  }
  // Canvas layers first (D5 "Per layer"), in the order a CanvasLayer's NOTIFICATION_ENTER_TREE and
  // its deferred update_draw_order issue them (canvas_layer.cpp:181-184, :204-207): attach (which
  // resets the stacking to (0,0)), canvas transform, follow-viewport parent, stacking.
  if (sabotage != AdoptSabotage::SkipLayers) {
    for (const AdoptedLayer &layer : plan.layers) {
      mirror.adopt_canvas(layer.canvas, frame);
      mirror.viewport_attach_canvas(layer.viewport, layer.canvas, frame);
      mirror.viewport_set_canvas_transform(layer.viewport, layer.canvas, layer.xform, frame);
      if (layer.follow_viewport) {
        mirror.canvas_set_parent(layer.canvas, layer.follow_parent, frame);
      }
      mirror.viewport_set_canvas_stacking(layer.viewport, layer.canvas, layer.layer, layer.index,
                                          frame);
      ++stats->canvases;
      ++stats->layers;
      if (layer.surface) {
        ++stats->viewport_layers;
      }
    }
  }
  // Items in tree order, so every parent exists before its children are appended to it.
  for (const AdoptedItem &item : plan.items) {
    apply_adopted_item(mirror, item, sabotage, frame, stats);
  }
  // CanvasModulate (canvas_modulate.cpp:33-60): the active one per canvas sets its colour.
  for (const auto &entry : plan.canvas_modulates) {
    mirror.canvas_set_modulate(entry.first, entry.second, frame);
    ++stats->canvas_modulates;
  }
  stats->non_root_viewports = plan.non_root_viewports;
}

namespace {

// ------------------------------------------------------------------------- the engine walk

// Method hashes from `godot --dump-extension-api` of Godot 4.5.1 (4.5.1.stable.official.
// f62fdbde1), as rs_root_query.cpp. A hash that does not match the running engine makes
// classdb_get_method_bind return null, and the stream refuses `adopt-unavailable` before arming
// anything. ptrcall encodes every integer and enum as int64, a bool as uint8, a float as double.
// `_top_level_raise_self` is bound (canvas_item.cpp:1297) but omitted from the dump (a leading
// underscore); a method's hash covers only its signature, so it is queue_redraw's (void, no
// arguments, non-const).
struct BindSpec {
  const char *cls;
  const char *method;
  std::int64_t hash;
};

enum BindId : int {
  kEngineGetMainLoop,
  kEngineGetProcessFrames,
  kOsGetMainThreadId,
  kOsGetThreadCallerId,
  kSceneTreeGetRoot,
  kNodeGetChildCount,
  kNodeGetChild,
  kNodeGetIndex,
  kNodeGetParent,
  kNodeGetViewport,
  kNodeIsInsideTree,
  kObjectGetInstanceId,
  kViewportGetViewportRid,
  kViewportFindWorld2d,
  kWorld2dGetCanvas,
  kItemGetCanvasItem,
  kItemIsVisibleInTree,
  kItemIsTopLevel,
  kItemGetModulate,
  kItemGetSelfModulate,
  kItemGetZIndex,
  kItemIsZRelative,
  kItemIsBehind,
  kItemGetTransform,
  kItemGetCanvas,
  kItemGetMaterial,
  kItemGetUseParentMaterial,
  kItemGetVisibilityLayer,
  kItemGetTextureFilter,
  kItemGetTextureRepeat,
  kItemQueueRedraw,
  kItemTopLevelRaiseSelf,
  kLayerGetCanvas,
  kLayerGetLayer,
  kLayerGetTransform,
  kLayerIsFollowingViewport,
  kLayerGetFollowViewportScale,
  kLayerGetCustomViewport,
  kModulateGetColor,
  kResourceGetRid,
  kParallaxLayerGetMirroring,
  kParallax2dGetRepeatSize,
  kParallax2dGetRepeatTimes,
  // CG1 (render-stream-10.md "Capture"/"Adoption").
  kItemGetClipChildrenMode,
  kCanvasGroupGetClearMargin,
  kCanvasGroupGetFitMargin,
  kCanvasGroupIsUsingMipmaps,
  kBackBufferCopyGetCopyMode,
  kBackBufferCopyGetRect,
  // UIT (render-stream-11.md "As built (UIT)").
  kCpuParticles2dGetUseLocalCoordinates,
  // G8r: lazy resource adoption (D6, D7).
  kRsTexture2dGet,
  kRsTextureGetPath,
  kRsMeshGetSurfaceCount,
  kRsMeshGetSurface,
  kRsMeshGetCustomAabb,
  // PM9 (late-arm multimesh adoption): the multimesh buffer read-back (LAR2: the allocation, mesh,
  // visible count and custom AABB come from the registry).
  kRsMultimeshGetBuffer,
  kRsMultimeshGetVisibleInstances,
  kRsMultimeshGetCustomAabb,
  kRsShaderGetCode,
  kRsShaderGetParameterList,
  kRsShaderGetDefaultTexture,
  kRsMaterialGetParam,
  kRsParticlesGetEmitting,
  kRsParticlesRestart,
  // PM9 (late-arm canvas texture adoption): the CanvasTexture resource's getters.
  kCtexGetDiffuseTexture,
  kCtexGetNormalTexture,
  kCtexGetSpecularTexture,
  kCtexGetTextureFilter,
  kCtexGetTextureRepeat,
  kTsmGetPrimaryInterface,
  kTsFontGetSizeCacheList,
  kTsFontGetTextureCount,
  kTsFontGetTextureImage,
  kTsFontGetGlyphList,
  kTsFontGetGlyphTextureIdx,
  kTsFontGetGlyphTextureRid,
  kThemeDbGetFallbackFont,
  kThemeDbGetDefaultTheme,
  kThemeDbGetProjectTheme,
  kThemeGetDefaultFont,
  kFontGetRids,
  kLoaderListDirectory,
  kLoaderExtensions,
  kDirOpen,
  kDirBegin,
  kDirNext,
  kDirIsDir,
  kDirEnd,
  kDirHidden,
  kDirNavigational,
  kLoaderHasCached,
  kLoaderGetCachedRef,
  kImageGetWidth,
  kImageGetHeight,
  kImageGetFormat,
  kImageHasMipmaps,
  // G8m: pre-arm materials and shaders (D11, D12).
  kShaderGetCode,
  kShaderSetCode,
  kShaderGetDefaultTextureParameter,
  kShaderMaterialGetShader,
  kShaderMaterialGetShaderParameter,
  kCimGetBlendMode,
  kCimGetLightMode,
  kCimGetParticlesAnimation,
  kCimGetParticlesAnimHFrames,
  kCimGetParticlesAnimVFrames,
  kCimGetParticlesAnimLoop,
  kResourceGetPath,
  kResourceSetPathCache,
  kObjectConnect,
  kObjectDisconnect,
  kRsCanvasItemGetInstanceShaderParameterList,
  kRsCanvasItemGetInstanceShaderParameter,
  kRsCanvasItemGetInstanceShaderParameterDefault,
  // an item's identity.
  kObjectGetClass,
  kObjectGetScript,
  kObjectHasMeta,
  kObjectGetMeta,
  kNodeGetSceneFilePath,
  kNodeGetOwner,
  kNodeGetPathTo,
  kNodeIsInGroup,
  // item_meta v2's mouse_filter.
  kControlGetMouseFilter,
  kControlGetMouseFilterWithOverride,
  kObjectHasMethod,
  kBindCount,
};

const BindSpec kBinds[kBindCount] = {
    {"Engine", "get_main_loop", 1016888095LL},
    {"Engine", "get_process_frames", 3905245786LL},
    {"OS", "get_main_thread_id", 3905245786LL},
    {"OS", "get_thread_caller_id", 3905245786LL},
    {"SceneTree", "get_root", 1757182445LL},
    {"Node", "get_child_count", 894402480LL},     // (bool include_internal) -> int
    {"Node", "get_child", 541253412LL},           // (int idx, bool include_internal) -> Node
    {"Node", "get_index", 894402480LL},           // (bool include_internal) -> int
    {"Node", "get_parent", 3160264692LL},         // -> Node (LATE-RES: the item's node parent)
    {"Node", "get_viewport", 3596683776LL},       // -> Viewport
    {"Node", "is_inside_tree", 36873697LL},
    {"Object", "get_instance_id", 3905245786LL},
    {"Viewport", "get_viewport_rid", 2944877500LL},
    {"Viewport", "find_world_2d", 2339128592LL},  // -> World2D
    {"World2D", "get_canvas", 2944877500LL},
    {"CanvasItem", "get_canvas_item", 2944877500LL},
    {"CanvasItem", "is_visible_in_tree", 36873697LL},
    {"CanvasItem", "is_set_as_top_level", 36873697LL},
    {"CanvasItem", "get_modulate", 3444240500LL},
    {"CanvasItem", "get_self_modulate", 3444240500LL},
    {"CanvasItem", "get_z_index", 3905245786LL},
    {"CanvasItem", "is_z_relative", 36873697LL},
    {"CanvasItem", "is_draw_behind_parent_enabled", 36873697LL},
    {"CanvasItem", "get_transform", 3814499831LL},
    {"CanvasItem", "get_canvas", 2944877500LL},
    {"CanvasItem", "get_material", 5934680LL},    // -> Material (a Ref)
    {"CanvasItem", "get_use_parent_material", 36873697LL},
    {"CanvasItem", "get_visibility_layer", 3905245786LL},
    {"CanvasItem", "get_texture_filter", 121960042LL},
    {"CanvasItem", "get_texture_repeat", 2667158319LL},
    {"CanvasItem", "queue_redraw", 3218959716LL},
    {"CanvasItem", "_top_level_raise_self", 3218959716LL},
    {"CanvasLayer", "get_canvas", 2944877500LL},
    {"CanvasLayer", "get_layer", 3905245786LL},
    {"CanvasLayer", "get_transform", 3814499831LL},
    {"CanvasLayer", "is_following_viewport", 36873697LL},
    {"CanvasLayer", "get_follow_viewport_scale", 1740695150LL},
    {"CanvasLayer", "get_custom_viewport", 3160264692LL},  // -> Node
    {"CanvasModulate", "get_color", 3444240500LL},
    {"Resource", "get_rid", 2944877500LL},
    {"ParallaxLayer", "get_mirroring", 3341600327LL},
    {"Parallax2D", "get_repeat_size", 3341600327LL},
    {"Parallax2D", "get_repeat_times", 3905245786LL},
    // CG1 (render-stream-10.md "Capture"/"Adoption"), every one const.
    {"CanvasItem", "get_clip_children_mode", 3581808349LL},  // -> CanvasItem.ClipChildrenMode
    {"CanvasGroup", "get_clear_margin", 1740695150LL},       // -> float
    {"CanvasGroup", "get_fit_margin", 1740695150LL},         // -> float
    {"CanvasGroup", "is_using_mipmaps", 36873697LL},         // -> bool
    {"BackBufferCopy", "get_copy_mode", 3271169440LL},       // -> BackBufferCopy.CopyMode
    {"BackBufferCopy", "get_rect", 1639390495LL},            // -> Rect2
    // UIT (render-stream-11.md "As built (UIT)"), const.
    {"CPUParticles2D", "get_use_local_coordinates", 36873697LL},  // -> bool
    // Every one read-only.
    {"RenderingServer", "texture_2d_get", 4206205781LL},          // (RID) -> Image
    {"RenderingServer", "texture_get_path", 642473191LL},        // (RID) -> String
    {"RenderingServer", "mesh_get_surface_count", 2198884583LL},  // (RID) -> int
    {"RenderingServer", "mesh_get_surface", 186674697LL},         // (RID, int) -> Dictionary
    {"RenderingServer", "mesh_get_custom_aabb", 974181306LL},     // (RID) -> AABB
    // PM9 (late-arm multimesh adoption), read-only and const.
    {"RenderingServer", "multimesh_get_buffer", 3964669176LL},  // (RID) -> PackedFloat32Array
    {"RenderingServer", "multimesh_get_visible_instances", 2198884583LL},
    {"RenderingServer", "multimesh_get_custom_aabb", 974181306LL},
    {"RenderingServer", "shader_get_code", 642473191LL},
    {"RenderingServer", "get_shader_parameter_list", 2684255073LL},
    {"RenderingServer", "shader_get_default_texture_parameter", 1464608890LL},
    {"RenderingServer", "material_get_param", 2621281810LL},
    {"RenderingServer", "particles_get_emitting", 3521089500LL},
    {"RenderingServer", "particles_restart", 2722037293LL},
    // PM9 (late-arm canvas texture adoption), every one read-only and const.
    {"CanvasTexture", "get_diffuse_texture", 3635182373LL},   // -> Texture2D
    {"CanvasTexture", "get_normal_texture", 3635182373LL},    // -> Texture2D
    {"CanvasTexture", "get_specular_texture", 3635182373LL},  // -> Texture2D
    {"CanvasTexture", "get_texture_filter", 121960042LL},     // -> CanvasItem.TextureFilter
    {"CanvasTexture", "get_texture_repeat", 2667158319LL},    // -> CanvasItem.TextureRepeat
    {"TextServerManager", "get_primary_interface", 905850878LL},  // -> TextServer
    {"TextServer", "font_get_size_cache_list", 2684255073LL},     // (RID) -> Array[Vector2i]
    {"TextServer", "font_get_texture_count", 1311001310LL},       // (RID, Vector2i) -> int
    {"TextServer", "font_get_texture_image", 2451761155LL},       // (RID, Vector2i, int) -> Image
    {"TextServer", "font_get_glyph_list", 46086620LL},            // (RID, Vector2i) -> int32[]
    {"TextServer", "font_get_glyph_texture_idx", 4292800474LL},   // (RID, Vector2i, int) -> int
    {"TextServer", "font_get_glyph_texture_rid", 1451696141LL},   // (RID, Vector2i, int) -> RID
    {"ThemeDB", "get_fallback_font", 3656929885LL},               // -> Font
    {"ThemeDB", "get_default_theme", 754276358LL},                // -> Theme
    {"ThemeDB", "get_project_theme", 754276358LL},                // -> Theme
    {"Theme", "get_default_font", 3229501585LL},                  // -> Font
    {"Font", "get_rids", 3995934104LL},                           // -> Array[RID]
    {"ResourceLoader", "list_directory", 3538744774LL},           // (String) -> String[]
    {"ResourceLoader", "get_recognized_extensions_for_type", 3538744774LL},
    {"DirAccess", "open", 1923528528LL},
    {"DirAccess", "list_dir_begin", 166280745LL},
    {"DirAccess", "get_next", 2841200299LL},
    {"DirAccess", "current_is_dir", 36873697LL},
    {"DirAccess", "list_dir_end", 3218959716LL},
    {"DirAccess", "set_include_hidden", 2586408642LL},
    {"DirAccess", "set_include_navigational", 2586408642LL},
    {"ResourceLoader", "has_cached", 2323990056LL},               // (String) -> bool
    {"ResourceLoader", "get_cached_ref", 1748875256LL},           // (String) -> Resource
    {"Image", "get_width", 3905245786LL},
    {"Image", "get_height", 3905245786LL},
    {"Image", "get_format", 3847873762LL},
    {"Image", "has_mipmaps", 36873697LL},
    // set_code and set_path_cache act on the capture's own
    // temporary Shader only; connect/disconnect add and remove the node map's one callable.
    {"Shader", "get_code", 201670096LL},                          // -> String
    {"Shader", "set_code", 83702148LL},                           // (String)
    {"Shader", "get_default_texture_parameter", 4213877425LL},    // (StringName, int) -> Texture
    {"ShaderMaterial", "get_shader", 2078273437LL},               // -> Shader
    {"ShaderMaterial", "get_shader_parameter", 2760726917LL},     // (StringName) -> Variant
    {"CanvasItemMaterial", "get_blend_mode", 3318684035LL},
    {"CanvasItemMaterial", "get_light_mode", 3863292382LL},
    {"CanvasItemMaterial", "get_particles_animation", 36873697LL},
    {"CanvasItemMaterial", "get_particles_anim_h_frames", 3905245786LL},
    {"CanvasItemMaterial", "get_particles_anim_v_frames", 3905245786LL},
    {"CanvasItemMaterial", "get_particles_anim_loop", 36873697LL},
    {"Resource", "get_path", 201670096LL},                        // -> String
    {"Resource", "set_path_cache", 83702148LL},                   // (String)
    {"Object", "connect", 1518946055LL},                          // (StringName, Callable, int)
    {"Object", "disconnect", 1874754934LL},                       // (StringName, Callable)
    {"RenderingServer", "canvas_item_get_instance_shader_parameter_list", 2684255073LL},
    {"RenderingServer", "canvas_item_get_instance_shader_parameter", 2621281810LL},
    {"RenderingServer", "canvas_item_get_instance_shader_parameter_default_value", 2621281810LL},
    {"Object", "get_class", 201670096LL},               // -> String
    {"Object", "get_script", 1214101251LL},             // -> Variant
    {"Object", "has_meta", 2619796661LL},               // (StringName) -> bool
    {"Object", "get_meta", 3990617847LL},               // (StringName, Variant) -> Variant
    {"Node", "get_scene_file_path", 201670096LL},       // -> String
    {"Node", "get_owner", 3160264692LL},                // -> Node
    {"Node", "get_path_to", 498846349LL},               // (Node, bool) -> NodePath
    {"Node", "is_in_group", 2619796661LL},              // (StringName) -> bool
    {"Control", "get_mouse_filter", 1572545674LL},                // -> Control.MouseFilter
    {"Control", "get_mouse_filter_with_override", 1572545674LL},  // -> Control.MouseFilter
    {"Object", "has_method", 2619796661LL},                       // (StringName) -> bool
};

// VS2 (viewport-surfaces-design.md Q3b(3), Q4): the viewport walk's and the node route's binds,
// resolved only when viewports are live (a missing one then refuses `adopt-unavailable`; when not
// live they are never looked up, so an engine without 3D still adopts as before). Same dump as
// kBinds; every one const and read-only. Viewport.get_viewport_rid and find_world_2d,
// World2D.get_canvas, CanvasLayer.get_custom_viewport and Resource.get_rid are kBinds'.
enum VpBindId : int {
  kVpRsGetUpdateMode,
  kVpSubGetSize,
  kVpSubGetClearMode,
  kVpSubGetUpdateMode,
  kVpWindowGetSize,
  kVpWindowIsVisible,
  kVpHasTransparentBg,
  kVpIs3dDisabled,
  kVpGetCanvasCullMask,
  kVpGetDefaultFilter,
  kVpGetDefaultRepeat,
  kVpSnapTransforms,
  kVpSnapVertices,
  kVpGetCanvasTransform,
  kVpGetFinalTransform,
  kVpIsUsingHdr2d,
  kVpGetMsaa2d,
  kVpGetCamera3d,
  kVpFindWorld3d,
  kVpWorld3dGetScenario,
  kVpGetTexture,
  kVpWindowIsEmbedded,
  kVpIsEmbeddingSubwindows,
  kVpRsGetTexture,
  // the node route
  kVpObjectGetPropertyList,
  kVpObjectGet,
  kVpResourceGetLocalScene,
  kVpVtGetViewportPath,
  kVpNodeGetNodeOrNull,
  kVpBindCount,
};

const BindSpec kVpBinds[kVpBindCount] = {
    {"RenderingServer", "viewport_get_update_mode", 3803901472LL},  // (RID) -> ViewportUpdateMode
    {"SubViewport", "get_size", 3690982128LL},                      // -> Vector2i
    {"SubViewport", "get_clear_mode", 331324495LL},                 // -> SubViewport.ClearMode
    {"SubViewport", "get_update_mode", 2980171553LL},               // -> SubViewport.UpdateMode
    {"Window", "get_size", 3690982128LL},                           // -> Vector2i
    {"Window", "is_visible", 36873697LL},                           // -> bool
    {"Viewport", "has_transparent_background", 36873697LL},
    {"Viewport", "is_3d_disabled", 36873697LL},
    {"Viewport", "get_canvas_cull_mask", 3905245786LL},             // -> int
    {"Viewport", "get_default_canvas_item_texture_filter", 896601198LL},
    {"Viewport", "get_default_canvas_item_texture_repeat", 4049774160LL},
    {"Viewport", "is_snap_2d_transforms_to_pixel_enabled", 36873697LL},
    {"Viewport", "is_snap_2d_vertices_to_pixel_enabled", 36873697LL},
    {"Viewport", "get_canvas_transform", 3814499831LL},             // -> Transform2D
    {"Viewport", "get_final_transform", 3814499831LL},              // stretch * global canvas
    {"Viewport", "is_using_hdr_2d", 36873697LL},
    {"Viewport", "get_msaa_2d", 2542055527LL},                      // -> Viewport.MSAA
    {"Viewport", "get_camera_3d", 2285090890LL},                    // -> Camera3D (an Object)
    {"Viewport", "find_world_3d", 317588385LL},                     // -> World3D (a Ref)
    {"World3D", "get_scenario", 2944877500LL},                      // -> RID
    {"Viewport", "get_texture", 1746695840LL},                      // -> ViewportTexture (a Ref)
    {"Window", "is_embedded", 36873697LL},                          // -> bool
    {"Viewport", "is_embedding_subwindows", 36873697LL},            // -> bool
    // Hooked: the walk's one RS call, made after the plan is applied (adopt_at_arm), so the
    // hook's own taps map a rendered host's render target to the now-known viewport.
    {"RenderingServer", "viewport_get_texture", 3814569979LL},      // (RID) -> RID
    {"Object", "get_property_list", 3995934104LL},                  // -> Array[Dictionary]
    {"Object", "get", 2760726917LL},                                // (StringName) -> Variant
    {"Resource", "get_local_scene", 3160264692LL},                  // -> Node
    {"ViewportTexture", "get_viewport_path_in_scene", 4075236667LL},  // -> NodePath
    {"Node", "get_node_or_null", 2734337346LL},                     // (NodePath) -> Node
};

GDExtensionMethodBindPtr g_bind[kBindCount] = {};
bool g_binds_resolved = false;
GDExtensionMethodBindPtr g_vp_bind[kVpBindCount] = {};
bool g_vp_binds_resolved = false;
std::atomic<bool> g_vp_live{false};
std::thread::id g_vp_main;
// Render-target texture RID -> its adopted viewport, learned at arm through the hooked
// viewport_get_texture (rendered host; the registry has no record of a viewport created before the
// hooks). Main thread; cleared at each arm.
std::unordered_map<std::uint64_t, std::uint64_t> g_adopted_rt;

bool render_target_viewport(std::uint64_t rt, std::uint64_t *viewport) {
  if (rt == 0) return false;
  std::uint64_t vp = 0;
  if (!rs::registry_viewport_of_texture(rt, &vp)) {
    const auto it = g_adopted_rt.find(rt);
    if (it == g_adopted_rt.end()) return false;
    vp = it->second;
  }
  if (viewport != nullptr) *viewport = vp;
  return true;
}
std::unordered_map<std::uint64_t, std::uint64_t> g_item_nodes;
// Entered RIDs are always a subset of the node map, even while no viewer asks for a pass.
std::unordered_set<std::uint64_t> g_tag_entered;
bool g_tag_no_reentry = false;
// G8m: the walk's items that draw with a material (own or inherited), for their instance params.
std::vector<std::uint64_t> g_walk_material_items;
// G8m: guards g_item_nodes once SceneTree.node_added can write it (any thread that adds a node).
std::mutex g_node_mutex;

bool resolve_binds(std::string *missing) {
  if (g_iface.classdb_get_method_bind == nullptr || g_iface.object_method_bind_ptrcall == nullptr ||
      g_iface.classdb_get_class_tag == nullptr || g_iface.object_cast_to == nullptr ||
      g_iface.ref_get_object == nullptr || g_iface.ref_set_object == nullptr ||
      g_iface.image_ptr == nullptr || g_iface.variant_get_ptr_constructor == nullptr ||
      g_iface.variant_get_ptr_destructor == nullptr ||
      g_iface.get_variant_to_type_constructor == nullptr ||
      g_iface.get_variant_from_type_constructor == nullptr || g_iface.variant_destroy == nullptr ||
      g_iface.variant_get_ptr_builtin_method == nullptr ||
      g_iface.array_operator_index_const == nullptr ||
      g_iface.string_new_with_utf8_chars == nullptr || g_iface.string_to_utf8_chars == nullptr ||
      g_iface.classdb_construct_object2 == nullptr || g_iface.object_destroy == nullptr ||
      g_iface.callable_custom_create2 == nullptr ||
      g_iface.object_get_instance_from_id == nullptr || g_iface.get_godot_version2 == nullptr) {
    *missing = "GDExtension interface (method binds, cast_to, refs, variants, arrays, objects, "
               "callables)";
    return false;
  }
  for (int i = 0; i < kBindCount; ++i) {
    if (g_bind[i] == nullptr) {
      g_bind[i] = method_bind(kBinds[i].cls, kBinds[i].method, kBinds[i].hash);
    }
    if (i >= kLoaderExtensions && i <= kDirNavigational) continue;
    if (g_bind[i] == nullptr) {
      *missing = std::string(kBinds[i].cls) + "." + kBinds[i].method;
      return false;
    }
  }
  g_binds_resolved = true;
  return true;
}

bool resolve_vp_binds(std::string *missing) {
  for (int i = 0; i < kVpBindCount; ++i) {
    if (g_vp_bind[i] == nullptr) {
      g_vp_bind[i] = method_bind(kVpBinds[i].cls, kVpBinds[i].method, kVpBinds[i].hash);
    }
    if (g_vp_bind[i] == nullptr) {
      *missing = std::string(kVpBinds[i].cls) + "." + kVpBinds[i].method;
      return false;
    }
  }
  g_vp_binds_resolved = true;
  return true;
}

void ptrcall(BindId id, void *instance, const GDExtensionConstTypePtr *args, void *ret) {
  g_iface.object_method_bind_ptrcall(g_bind[id], instance, args, ret);
}

void vp_ptrcall(VpBindId id, void *instance, const GDExtensionConstTypePtr *args, void *ret) {
  g_iface.object_method_bind_ptrcall(g_vp_bind[id], instance, args, ret);
}

std::int64_t get_int(BindId id, void *instance) {
  std::int64_t out = 0;
  ptrcall(id, instance, nullptr, &out);
  return out;
}

bool get_bool(BindId id, void *instance) {
  std::uint8_t out = 0;
  ptrcall(id, instance, nullptr, &out);
  return out != 0;
}

std::uint64_t get_rid(BindId id, void *instance) {
  std::uint64_t out = 0;
  ptrcall(id, instance, nullptr, &out);
  return out;
}

void *get_object(BindId id, void *instance) {
  void *out = nullptr;
  ptrcall(id, instance, nullptr, &out);
  return out;
}

// Transform2D and Color are real_t (float) on the release template: six and four floats.
rs2::Xform get_xform(BindId id, void *instance) {
  alignas(16) float raw[8] = {};
  ptrcall(id, instance, nullptr, raw);
  return {raw[0], raw[1], raw[2], raw[3], raw[4], raw[5]};
}

rs2::Color4 get_color(BindId id, void *instance) {
  alignas(16) float raw[4] = {1.0f, 1.0f, 1.0f, 1.0f};
  ptrcall(id, instance, nullptr, raw);
  return {raw[0], raw[1], raw[2], raw[3]};
}

void get_vector2(BindId id, void *instance, float out[2]) {
  alignas(16) float raw[4] = {};
  ptrcall(id, instance, nullptr, raw);
  out[0] = raw[0];
  out[1] = raw[1];
}

std::int64_t child_count(void *node) {
  const std::uint8_t internal = 1;
  const GDExtensionConstTypePtr args[1] = {&internal};
  std::int64_t out = 0;
  ptrcall(kNodeGetChildCount, node, args, &out);
  return out;
}

void *child_at(void *node, std::int64_t index) {
  const std::uint8_t internal = 1;
  const GDExtensionConstTypePtr args[2] = {&index, &internal};
  void *out = nullptr;
  ptrcall(kNodeGetChild, node, args, &out);
  return out;
}

std::int32_t node_index(void *node) {
  const std::uint8_t internal = 1;  // update_draw_order's get_index() default (node.h:543)
  const GDExtensionConstTypePtr args[1] = {&internal};
  std::int64_t out = 0;
  ptrcall(kNodeGetIndex, node, args, &out);
  return static_cast<std::int32_t>(out);
}

// The RID of a Ref<Resource>-returning getter's object, 0 when null.
std::uint64_t ref_rid(BindId getter, void *instance) {
  RefHolder ref;
  if (!ref.call(g_bind[getter], instance) || ref.object() == nullptr) {
    return 0;
  }
  return get_rid(kResourceGetRid, ref.object());
}

std::uint64_t world_canvas_of(void *viewport) {
  RefHolder world;
  if (!world.call(g_bind[kViewportFindWorld2d], viewport) || world.object() == nullptr) {
    return 0;
  }
  return get_rid(kWorld2dGetCanvas, world.object());
}

// Class tags, resolved once per walk (iface.h cast_to builds a StringName per call).
struct Tags {
  void *viewport = nullptr, *canvas_item = nullptr, *canvas_layer = nullptr, *light = nullptr,
       *parallax_layer = nullptr, *parallax2d = nullptr, *canvas_modulate = nullptr,
       *canvas_group = nullptr, *back_buffer_copy = nullptr, *cpu_particles_2d = nullptr,
       *sub_viewport = nullptr, *window = nullptr;  // VS2
  static void *tag(const char *name) {
    StringName n(name);
    return g_iface.classdb_get_class_tag(n.ptr());
  }
  void resolve() {
    viewport = tag("Viewport");
    canvas_item = tag("CanvasItem");
    canvas_layer = tag("CanvasLayer");
    light = tag("Light2D");
    parallax_layer = tag("ParallaxLayer");
    parallax2d = tag("Parallax2D");
    canvas_modulate = tag("CanvasModulate");
    canvas_group = tag("CanvasGroup");
    back_buffer_copy = tag("BackBufferCopy");
    cpu_particles_2d = tag("CPUParticles2D");
    sub_viewport = tag("SubViewport");
    window = tag("Window");
  }
};

void *as(void *object, void *tag) {
  return object != nullptr && tag != nullptr ? g_iface.object_cast_to(object, tag) : nullptr;
}

// Which node-class extras read_item reads (AdoptConfig's planned hooks, CG1/UIT).
struct ItemReadOptions {
  bool canvas_group = false;        // CG1: AdoptConfig::canvas_group
  bool copy_to_backbuffer = false;  // CG1: AdoptConfig::copy_to_backbuffer
  bool identity_transform = false;  // UIT: AdoptConfig::identity_transform
};

// One CanvasItem node's RS state, as its setters and NOTIFICATION_ENTER_TREE declared it to the
// server -- shared by the arm-time walk and the node_added adoption of a pooled pre-arm item
// (LATE-RES), so both read an item the same way. `parent_item`: the node's parent when it is a
// CanvasItem (else null); `parent_filter` / `parent_repeat` that parent's resolved texture
// filter/repeat caches. A top-level item has no parent item (CanvasItem::get_parent_item,
// canvas_item.cpp:547), so it neither hangs under nor inherits from its node parent.
AdoptedItem read_item(void *node, void *item, void *parent_item, std::int32_t parent_filter,
                      std::int32_t parent_repeat, const Tags &tags, const ItemReadOptions &opts) {
  AdoptedItem a;
  a.rid = get_rid(kItemGetCanvasItem, item);
  const bool top_level = get_bool(kItemIsTopLevel, item);
  // canvas_item.cpp:237-289: the parent item is null for a top-level item and for one whose
  // node parent is not a CanvasItem; such an item joins its canvas's group.
  void *effective_parent = top_level ? nullptr : parent_item;
  if (effective_parent != nullptr) {
    a.parent = get_rid(kItemGetCanvasItem, effective_parent);
    a.child_index = node_index(item);
  } else {
    a.parent = get_rid(kItemGetCanvas, item);
    a.group_member = true;
  }
  a.xform = get_xform(kItemGetTransform, item);
  a.modulate = get_color(kItemGetModulate, item);
  a.self_modulate = get_color(kItemGetSelfModulate, item);
  a.visible = get_bool(kItemIsVisibleInTree, item);
  a.z_index = static_cast<std::int32_t>(get_int(kItemGetZIndex, item));
  a.z_relative = get_bool(kItemIsZRelative, item);
  a.behind = get_bool(kItemIsBehind, item);
  a.visibility_layer = static_cast<std::uint32_t>(get_int(kItemGetVisibilityLayer, item));
  // _refresh_texture_filter_cache (canvas_item.cpp:1585-1599): PARENT_NODE (0) inherits the
  // parent item's cache, or DEFAULT (0) without a parent item; the scene enum's other values
  // equal the server's.
  const std::int32_t filter = static_cast<std::int32_t>(get_int(kItemGetTextureFilter, item));
  const std::int32_t repeat = static_cast<std::int32_t>(get_int(kItemGetTextureRepeat, item));
  a.texture_filter = filter != 0 ? filter : (effective_parent != nullptr ? parent_filter : 0);
  a.texture_repeat = repeat != 0 ? repeat : (effective_parent != nullptr ? parent_repeat : 0);
  a.material = ref_rid(kItemGetMaterial, item);
  a.use_parent_material = get_bool(kItemGetUseParentMaterial, item);
  if (as(node, tags.light) != nullptr) {
    a.light = true;  // light_2d.cpp:206 attaches on every enter
    a.light_canvas = get_rid(kItemGetCanvas, item);
  }
  if (as(node, tags.parallax_layer) != nullptr) {
    get_vector2(kParallaxLayerGetMirroring, node, a.mirroring_xy);
    a.mirroring = a.mirroring_xy[0] != 0.0f || a.mirroring_xy[1] != 0.0f;
  }
  if (as(node, tags.parallax2d) != nullptr) {
    get_vector2(kParallax2dGetRepeatSize, node, a.repeat_xy);
    a.repeat_times = static_cast<std::int32_t>(get_int(kParallax2dGetRepeatTimes, node));
    a.repeat = a.repeat_xy[0] != 0.0f || a.repeat_xy[1] != 0.0f;
  }
  if (opts.canvas_group) {
    if (as(node, tags.canvas_group) != nullptr) {
      // canvas_group.cpp:33-60, :115: every CanvasGroup setter (and its constructor) sends
      // the whole transparent group with fit_empty true; it ignores clip_children
      // (canvas_item.cpp:1699).
      double clear = 5.0;
      double fit = 10.0;
      ptrcall(kCanvasGroupGetClearMargin, node, nullptr, &clear);
      ptrcall(kCanvasGroupGetFitMargin, node, nullptr, &fit);
      a.canvas_group_mode = 3;
      a.clear_margin = static_cast<float>(clear);
      a.fit_empty = true;
      a.fit_margin = static_cast<float>(fit);
      a.blur_mipmaps = get_bool(kCanvasGroupIsUsingMipmaps, node);
    } else {
      // canvas_item.cpp:1688-1704: clip_children_mode 1/2 is the RS mode of the same value,
      // sent with the RS defaults (rendering_server.h:1626).
      const std::int64_t clip = get_int(kItemGetClipChildrenMode, item);
      if (clip == 1 || clip == 2) {
        a.canvas_group_mode = static_cast<std::int32_t>(clip);
      }
    }
  }
  if (opts.identity_transform && as(node, tags.cpu_particles_2d) != nullptr) {
    // cpu_particles_2d.cpp:110-115: the setter (and the constructor, with false) sends
    // !local_coords; nothing else in 4.5.1 makes the call.
    a.use_identity_transform = !get_bool(kCpuParticles2dGetUseLocalCoordinates, node);
  }
  if (opts.copy_to_backbuffer && as(node, tags.back_buffer_copy) != nullptr) {
    // back_buffer_copy.cpp:33-45: rect mode sends the rect, viewport mode Rect2(), disabled
    // nothing the mirror has not already got (null).
    const std::int64_t copy_mode = get_int(kBackBufferCopyGetCopyMode, node);
    if (copy_mode == 1) {
      alignas(16) float raw[4] = {};
      ptrcall(kBackBufferCopyGetRect, node, nullptr, raw);
      a.copy_to_backbuffer = true;
      a.copy_rect = {raw[0], raw[1], raw[2], raw[3]};
    } else if (copy_mode == 2) {
      a.copy_to_backbuffer = true;
      a.copy_rect = rs2::kZeroRect;
    }
  }
  return a;
}

// The tags and options the arm's walk read with, kept for the node_added adoption (LATE-RES).
Tags g_item_tags;
ItemReadOptions g_item_read;

// VS2 (Q4): one non-root viewport's RS state, read through kVpBinds (defined below, after the
// variant helpers). `enclosing`: the viewport the walk is inside (the RS parent).
AdoptedSurface read_viewport(void *vp, std::uint64_t enclosing, const Tags &tags);

struct Walker {
  Tags tags;
  void *root = nullptr;
  ItemReadOptions opts;
  AdoptPlan plan;
  // VS2: descend into non-root viewports (adopt_set_viewports_live), the root's RID, and the world
  // canvases already known (the root's, then each adopted surface's), so a shared World2D is
  // attached to every viewport that uses it but adopted once.
  bool viewports_live = false;
  std::uint64_t root_rid = 0;
  std::vector<std::uint64_t> world_canvases;
  // canvas RID -> the canvas group's members (top-level items) in tree order
  std::vector<std::pair<std::uint64_t, std::vector<void *>>> groups;
  std::vector<void *> item_nodes;  // every adopted item node, tree order
  std::vector<std::uint64_t> modulated_canvases;

  void add_group_member(std::uint64_t canvas, void *node) {
    for (auto &g : groups) {
      if (g.first == canvas) {
        g.second.push_back(node);
        return;
      }
    }
    groups.push_back({canvas, {node}});
  }

  // `parent_item`: the parent node when it is a CanvasItem (else null); `parent_filter` and
  // `parent_repeat` its resolved texture filter/repeat caches. `enclosing`: the RID of the viewport
  // the node draws into (the root's for the root's subtree).
  //
  // VS2: a Viewport is a Node, never a CanvasItem, so its children have no parent item: top-level
  // items join their canvas's group (get_canvas() is the surface's World2D canvas) and their
  // filter/repeat cache is the RS Default, which the surface's own default_filter/_repeat (read
  // into its AdoptedSurface) resolves at draw time, as Godot's does (canvas_item.cpp:1590-1596).
  void visit(void *node, void *parent_item, std::int32_t parent_filter, std::int32_t parent_repeat,
             std::uint64_t enclosing) {
    if (node != root && as(node, tags.viewport) != nullptr) {
      if (!viewports_live) {
        ++plan.non_root_viewports;  // its subtree draws into another viewport: never walked (D5)
        return;
      }
      AdoptedSurface surface = read_viewport(as(node, tags.viewport), enclosing, tags);
      if (surface.rid == 0) {
        ++plan.non_root_viewports;
        return;
      }
      surface.adopt_world_canvas =
          surface.world_canvas != 0 &&
          std::find(world_canvases.begin(), world_canvases.end(), surface.world_canvas) ==
              world_canvases.end();
      if (surface.adopt_world_canvas) {
        world_canvases.push_back(surface.world_canvas);
      }
      plan.viewports.push_back(surface);
      const std::uint64_t inner = surface.rid;
      const std::int64_t count = child_count(node);
      for (std::int64_t i = 0; i < count; ++i) {
        void *child = child_at(node, i);
        if (child != nullptr) {
          visit(child, nullptr, 0, 0, inner);
        }
      }
      return;
    }
    void *item = as(node, tags.canvas_item);
    std::int32_t filter_cache = 0;
    std::int32_t repeat_cache = 0;
    if (as(node, tags.canvas_layer) != nullptr) {
      AdoptedLayer layer;
      layer.canvas = get_rid(kLayerGetCanvas, node);
      void *custom = get_object(kLayerGetCustomViewport, node);
      void *vp = custom != nullptr ? as(custom, tags.viewport) : nullptr;
      if (vp == nullptr) {
        vp = get_object(kNodeGetViewport, node);
      }
      layer.viewport = vp != nullptr ? get_rid(kViewportGetViewportRid, vp) : 0;
      layer.surface = layer.viewport != 0 && layer.viewport != root_rid;
      layer.xform = get_xform(kLayerGetTransform, node);
      layer.layer = static_cast<std::int32_t>(get_int(kLayerGetLayer, node));
      layer.index = node_index(node);
      layer.follow_viewport = get_bool(kLayerIsFollowingViewport, node);
      if (layer.follow_viewport) {
        double scale = 1.0;
        ptrcall(kLayerGetFollowViewportScale, node, nullptr, &scale);
        layer.follow_scale = static_cast<float>(scale);
        layer.follow_parent = vp != nullptr ? world_canvas_of(vp) : 0;
      }
      if (layer.canvas != 0) {
        plan.layers.push_back(layer);
      }
    } else if (item != nullptr) {
      const AdoptedItem a =
          read_item(node, item, parent_item, parent_filter, parent_repeat, tags, opts);
      filter_cache = a.texture_filter;
      repeat_cache = a.texture_repeat;
      if (as(node, tags.canvas_modulate) != nullptr && a.visible) {
        const std::uint64_t canvas = get_rid(kItemGetCanvas, item);
        bool seen = false;
        for (std::uint64_t c : modulated_canvases) {
          seen = seen || c == canvas;
        }
        if (!seen && canvas != 0) {
          modulated_canvases.push_back(canvas);
          plan.canvas_modulates.push_back({canvas, get_color(kModulateGetColor, node)});
        }
      }
      if (a.rid != 0) {
        plan.items.push_back(a);
        item_nodes.push_back(item);
        g_item_nodes[a.rid] = static_cast<std::uint64_t>(get_int(kObjectGetInstanceId, item));
        if (a.material != 0 || a.use_parent_material) {
          g_walk_material_items.push_back(a.rid);
        }
        if (a.group_member) {
          add_group_member(a.parent, item);
        }
      }
    }
    const std::int64_t count = child_count(node);
    for (std::int64_t i = 0; i < count; ++i) {
      void *child = child_at(node, i);
      if (child != nullptr) {
        visit(child, item, filter_cache, repeat_cache, enclosing);
      }
    }
  }
};

std::uint64_t now_ns() {
  return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                        std::chrono::steady_clock::now().time_since_epoch())
                                        .count());
}

// Only the arm thread records phases. Nested phases charge exclusive time to their own bucket;
// frame-boundary/lazy adoption and off-main hooks do not read the clock for these diagnostics.
thread_local AdoptMaterialStats *g_arm_profile = nullptr;
using ArmTime = std::uint64_t AdoptMaterialStats::*;
thread_local ArmTime g_arm_phase = nullptr;
thread_local std::uint64_t g_arm_since = 0;
thread_local std::uint64_t (*g_arm_clock)() = now_ns;

// Texture lookup timing is shared with lazy adoption; use the arm clock only while profiling.
std::uint64_t arm_or_now_ns() { return g_arm_profile ? g_arm_clock() : now_ns(); }

void arm_phase(ArmTime phase) {
  const auto now = g_arm_clock();
  if (g_arm_phase) g_arm_profile->*g_arm_phase += now - g_arm_since;
  g_arm_since = now;
  g_arm_phase = phase;
}
struct ArmPhase {
  ArmTime previous = nullptr;
  explicit ArmPhase(ArmTime phase) {
    if (g_arm_profile) { previous = g_arm_phase; arm_phase(phase); }
  }
  void set(ArmTime phase) { if (g_arm_profile) arm_phase(phase); }
  ~ArmPhase() { if (g_arm_profile) arm_phase(previous); }
};


}  // namespace

bool adopt_binds_ready(std::string *missing) {
  std::string what;
  bool ok = g_binds_resolved || resolve_binds(&what);
  // VS2: the viewport walk's binds count only when viewports are live.
  if (ok && g_vp_live.load(std::memory_order_acquire) && !g_vp_binds_resolved) {
    ok = resolve_vp_binds(&what);
  }
  if (!ok && missing != nullptr) {
    *missing = what;
  }
  return ok;
}

bool adopt_on_main_thread(std::string *detail) {
  std::string missing;
  if (!adopt_binds_ready(&missing)) {
    if (detail != nullptr) {
      *detail = "cannot read the thread ids (" + missing + ")";
    }
    return false;
  }
  void *os = singleton_object("OS");
  if (os == nullptr) {
    if (detail != nullptr) {
      *detail = "no OS singleton";
    }
    return false;
  }
  const std::int64_t main_id = get_int(kOsGetMainThreadId, os);
  const std::int64_t caller_id = get_int(kOsGetThreadCallerId, os);
  if (main_id != caller_id && detail != nullptr) {
    *detail = "armed on thread " + std::to_string(caller_id) + ", main thread " +
              std::to_string(main_id);
  }
  return main_id == caller_id;
}

std::int64_t adopt_engine_process_frames() {
  if (!adopt_binds_ready(nullptr)) {
    return -1;
  }
  void *engine = singleton_object("Engine");
  return engine != nullptr ? get_int(kEngineGetProcessFrames, engine) : -1;
}

const std::unordered_map<std::uint64_t, std::uint64_t> &adopted_item_nodes() {
  return g_item_nodes;
}

AdoptStats adopt_at_arm(const AdoptConfig &config) {
  AdoptStats stats;
  stats.ran = true;
  {
    std::lock_guard<std::mutex> lock(g_node_mutex);
    g_item_nodes.clear();
    g_tag_entered.clear();
  }
  g_walk_material_items.clear();
  const std::uint64_t t0 = now_ns();
  std::string missing;
  if (!adopt_binds_ready(&missing)) {
    stats.error = "adopt-unavailable: " + missing;
    return stats;
  }
  void *engine = singleton_object("Engine");
  void *tree = engine != nullptr ? cast_to(get_object(kEngineGetMainLoop, engine), "SceneTree")
                                 : nullptr;
  void *root = tree != nullptr ? cast_to(get_object(kSceneTreeGetRoot, tree), "Viewport")
                               : nullptr;
  if (root == nullptr) {
    stats.error = "no SceneTree root";
    return stats;
  }
  Walker walker;
  walker.tags.resolve();
  walker.root = root;
  walker.opts.canvas_group = config.canvas_group;
  walker.opts.copy_to_backbuffer = config.copy_to_backbuffer;
  walker.opts.identity_transform = config.identity_transform;
  g_item_tags = walker.tags;  // LATE-RES: node_added reads a pooled item as the walk does
  g_item_read = walker.opts;
  walker.viewports_live = g_vp_live.load(std::memory_order_acquire);
  walker.root_rid = get_rid(kViewportGetViewportRid, root);
  if (walker.viewports_live) {
    const std::uint64_t root_world = world_canvas_of(root);
    if (root_world != 0) walker.world_canvases.push_back(root_world);
  }
  walker.visit(root, nullptr, 0, 0, walker.root_rid);
  const std::uint64_t t1 = now_ns();
  apply_adopt_plan(mirror_instance(), walker.plan, config.sabotage, config.arm_frame, &stats);
  // VS2 (D7, rendered host): each adopted viewport's render target. The call goes through the
  // hooked viewport_get_texture, whose taps map rt -> the viewport the plan just adopted (mirror and
  // hook log), as the constructor's call did for a born capture; RID() on the dummy.
  g_adopted_rt.clear();
  if (walker.viewports_live) {
    void *rs_singleton = singleton_object("RenderingServer");
    for (const AdoptedSurface &v : walker.plan.viewports) {
      if (rs_singleton == nullptr) break;
      const GDExtensionConstTypePtr args[1] = {&v.rid};
      std::uint64_t rt = 0;
      vp_ptrcall(kVpRsGetTexture, rs_singleton, args, &rt);
      if (rt != 0) g_adopted_rt[rt] = v.rid;
    }
  }
  const std::uint64_t t2 = now_ns();
  // D3's two engine requests. Every queue_redraw is deferred to this iteration's MessageQueue
  // flush, which runs before the frame callback publishes (D4); the re-raise runs now, through
  // the hooks, on items the mirror already holds.
  if (config.sabotage != AdoptSabotage::NoRedraw) {
    for (void *node : walker.item_nodes) {
      ptrcall(kItemQueueRedraw, node, nullptr, nullptr);
      ++stats.redraws;
    }
  }
  for (const auto &group : walker.groups) {
    for (void *node : group.second) {
      ptrcall(kItemTopLevelRaiseSelf, node, nullptr, nullptr);
    }
  }
  const std::uint64_t t3 = now_ns();
  stats.walk_ns = t1 - t0;
  stats.apply_ns = t2 - t1;
  stats.engine_ns = t3 - t2;
  stats.total_ns = t3 - t0;
  return stats;
}


// ===================================================================== G8r: resources by RID
//
//  and rs_adopt.h. Everything below runs inside a hook, before its mirror
// tap, so it never holds a hook lock while it calls the engine (the TextServer read-back may
// itself flush a page through the hooked texture_2d_update).

namespace {

std::atomic<bool> g_res_active{false};
// LAR2: the RenderingServer is the dummy (adopt_resources_begin), for the multimesh rules (O3).
std::atomic<bool> g_res_dummy_host{false};
std::atomic<int> g_res_fault{0};
std::thread::id g_res_main;
std::mutex g_res_mutex;  // guards the census, the refused map and the stats
AdoptResourceStats g_res_stats;
ReloadStats g_reload_stats;
std::vector<ReloadEntry> g_reload_entries;
std::size_t g_reload_entries_dropped = 0;
thread_local bool t_res_inside = false;

// the one refused map, RID -> reason, for
// every family adoption refuses (textures, meshes, multimeshes, emitters, process materials; RID
// values are unique across the engine's owners, so one map holds them all). It replaces G8r's
// three sets and PM7's two, with their one rule: cleared at stream begin, erased on free. Under
// g_res_mutex. The typed counters stay per family (AdoptResourceStats, EmitterAdoptStats). The
// residual reader's (item, material) and (material, shader) pairs (g_mat_refused_*) are not RIDs
// and stay with it (M12-M14).
enum class Refusal : std::uint8_t { Texture = 1, Mesh, Multimesh, Particles, ProcessMaterial };
RidMap<Refusal> g_refused;
std::atomic<std::uint32_t> g_refused_textures{0};
std::vector<RefusalRecord> g_refusal_records;
std::uint64_t g_refusal_records_dropped = 0;
RefusalCounts g_refusal_counts;

void record_refusal_locked(RefusalRecord record) {
  if (g_refusal_records.size() < kRefusalRecordCap)
    g_refusal_records.push_back(std::move(record));
  else ++g_refusal_records_dropped;
}

bool refused_locked(std::uint64_t rid) { return g_refused.find(rid) != g_refused.end(); }

// True when `rid` was not refused before (the caller counts it once).
bool refuse_locked(std::uint64_t rid, Refusal why) {
  if (refused_locked(rid)) {
    return false;
  }
  g_refused[rid] = why;
  if (why == Refusal::Texture) g_refused_textures.fetch_add(1, std::memory_order_release);
  return true;
}

bool is_refused(std::uint64_t rid) {
  std::lock_guard<std::mutex> lock(g_res_mutex);
  return refused_locked(rid);
}

bool refuse(std::uint64_t rid, Refusal why) {
  std::lock_guard<std::mutex> lock(g_res_mutex);
  return refuse_locked(rid, why);
}

// LAR6 (design R4 "Off-main references"): a reference from another thread to a kind whose adoption
// reads a getter (the getters, the TextServer and the resource cache are main-thread only, R6) is
// queued here, once per RID, and materialized at the frame boundary (adopt_frame_drain). It
// replaces "stays unknown until a main-thread reference". g_queue_mutex is a leaf: never held
// across an engine, mirror, registry or g_res_mutex call.
std::mutex g_queue_mutex;
std::vector<std::pair<std::uint64_t, RefKind>> g_queue;
RidMap<std::uint8_t> g_queued;  // 1: queued; 0: freed while queued (skipped at the drain)
std::atomic<bool> g_queue_nonempty{false};

void queue_offmain(std::uint64_t rid, RefKind ref) {
  OffmainGuard inflight;
  if (inflight.standby()) return;
  if (!g_res_active.load(std::memory_order_seq_cst)) return;
  {
    std::lock_guard<std::mutex> lock(g_queue_mutex);
    if (!g_res_active.load(std::memory_order_seq_cst)) return;
    const auto it = g_queued.find(rid);
    if (it != g_queued.end() && it->second != 0) {
      return;  // already queued
    }
    g_queued[rid] = 1;
    g_queue.emplace_back(rid, ref);
    g_queue_nonempty.store(true, std::memory_order_release);
  }
  std::lock_guard<std::mutex> lock(g_res_mutex);
  ++g_res_stats.offmain_queued;
}

void queue_reset() {
  std::lock_guard<std::mutex> lock(g_queue_mutex);
  g_queue.clear();
  g_queued.clear();
  g_queue_nonempty.store(false, std::memory_order_release);
}

// Main-thread admission/drain; frees may cancel from a hooked engine thread. This mutex is
// a leaf and is never held while calling the engine, registry or mirror.
std::mutex g_stage_mutex;
std::deque<std::uint64_t> g_stage_queue;
std::unordered_set<std::uint64_t> g_stage_pending;
AdoptStageStats g_stage_stats;
bool g_stage_on = false, g_stage_first_drain = true;
std::uint64_t g_stage_arm_ns = 0;
std::uint64_t (*g_stage_clock)() = nullptr;
thread_local std::uint64_t g_stage_current = 0;

std::uint64_t stage_now() { return g_stage_clock ? g_stage_clock() : now_ns(); }

bool stage_queue(std::uint64_t rid) {
  {
    std::lock_guard<std::mutex> lock(g_stage_mutex);
    if (!g_stage_on) return false;
    if (g_stage_pending.insert(rid).second) {
      g_stage_queue.push_back(rid);
      ++g_stage_stats.queued;
    }
  }
  mirror_instance().texture_stage_pending(rid);
  return true;
}

bool stage_pending(std::uint64_t rid) {
  std::lock_guard<std::mutex> lock(g_stage_mutex);
  return g_stage_pending.count(rid) != 0;
}

void stage_end() {
  std::lock_guard<std::mutex> lock(g_stage_mutex);
  g_stage_on = false;
  g_stage_queue.clear();
  g_stage_pending.clear();
}

// One glyph atlas page the census found (D7): its font cache and index.
struct FontPage {
  std::uint64_t font = 0;
  std::int32_t size[2] = {0, 0};  // the cache key font_get_size_cache_list names (size, outline)
  std::int64_t page = 0;
};

enum class CensusKind { Unknown, Font, Compressed, Canvas, Other };
struct CensusPath {
  std::string path;
  CensusKind kind = CensusKind::Unknown;
};
struct Census {
  std::vector<CensusPath> paths;
  bool fonts_validated = false;
  bool built = false;
  bool built_this_arm = false;
  std::vector<FontPage> pages;
  std::unordered_map<std::uint64_t, std::string> compressed;  // RID -> cache path
  std::unordered_map<std::uint64_t, std::string> canvas_textures;  // PM9: CanvasTexture RID -> path
};
Census g_census;

std::unordered_map<std::uint64_t, TextureProof> g_texture_proofs;  // under g_res_mutex
std::unordered_set<std::uint64_t> g_canvas_resource_rids;  // Class-proven wrappers, never images.

void remember_texture_proof(std::uint64_t rid, TextureProof proof) {
  if (!rid || proof == TextureProof::Unknown) return;
  std::lock_guard<std::mutex> lock(g_res_mutex);
  auto &stored = g_texture_proofs[rid];
  if (stored != TextureProof::Disproven) stored = proof;
}

TextureProof remembered_texture_proof(std::uint64_t rid) {
  std::lock_guard<std::mutex> lock(g_res_mutex);
  const auto it = g_texture_proofs.find(rid);
  return it == g_texture_proofs.end() ? TextureProof::Unknown : it->second;
}

bool gl_texture_readback() {
#ifdef GRC_ADOPT_TEST
  return adopt_test_readback_requires_2d();
#else
  return !g_res_dummy_host.load(std::memory_order_relaxed) &&
         canvas_texture_readback_requires_2d();
#endif
}

TextureProof texture_resource_proof(void *object, std::uint64_t rid) {
  if (!object || !gl_texture_readback()) return TextureProof::Unknown;
  static void *texture_2d = Tags::tag("Texture2D");
  static void *layered = Tags::tag("TextureLayered");
  static void *texture_3d = Tags::tag("Texture3D");
  static void *canvas = Tags::tag("CanvasTexture");
  if (as(object, canvas)) {
    std::lock_guard<std::mutex> lock(g_res_mutex);
    g_canvas_resource_rids.insert(rid);
    return TextureProof::Disproven;
  }
  if (as(object, layered) || as(object, texture_3d)) return TextureProof::Disproven;
  return as(object, texture_2d) ? TextureProof::Proven : TextureProof::Unknown;
}

// GL: the canvas items whose draws named a texture RID that arrived without proof. Recorded for
// cold references only (materialize returns before this for known and refused RIDs), read once by
// the guard, which then forgets the RID. Integers only, so off-main draws may record too.
std::unordered_map<std::uint64_t, std::vector<std::uint64_t>> g_texture_draw_items;  // g_res_mutex
constexpr std::size_t kDrawItemsPerTexture = 4;

void remember_draw_item(std::uint64_t rid, std::uint64_t item) {
  std::lock_guard<std::mutex> lock(g_res_mutex);
  auto &items = g_texture_draw_items[rid];
  if (items.size() < kDrawItemsPerTexture && std::find(items.begin(), items.end(), item) == items.end())
    items.push_back(item);
}

std::vector<std::uint64_t> take_draw_items(std::uint64_t rid) {
  std::lock_guard<std::mutex> lock(g_res_mutex);
  std::vector<std::uint64_t> items;
  const auto it = g_texture_draw_items.find(rid);
  if (it == g_texture_draw_items.end()) return items;
  items = std::move(it->second);
  g_texture_draw_items.erase(it);
  return items;
}


// LAR1: a CanvasTexture's channels are the registry's (rs_registry.h RegistryCanvasTexture), not
// a map of this file's: LATE-SPINE's g_ctex_channels moved there, recorded with GRC_ADOPT=arm only
// and armed or not.

AdoptFault fault() { return static_cast<AdoptFault>(g_res_fault.load(std::memory_order_acquire)); }

// A Ref<T> return slot: one pointer, released through ref_set_object.
struct RefSlot {
  void *slot = nullptr;
  RefSlot() = default;
  RefSlot(const RefSlot &) = delete;
  RefSlot &operator=(const RefSlot &) = delete;
  ~RefSlot() {
    if (slot != nullptr) {
      g_iface.ref_set_object(&slot, nullptr);
    }
  }
  void *object() const { return slot != nullptr ? g_iface.ref_get_object(&slot) : nullptr; }
};

// Held images are moved out before any engine reference is released.
RidMap<std::unique_ptr<RefSlot>> g_reload_sources;
RidMap<WarmEntry> g_warm;
WarmStats g_warm_stats;
bool g_warm_census_at_warm = false;
bool g_warm_pass_done = false;
bool g_warm_complete_noted = false;
std::uint64_t g_warm_jobs = 0, g_warm_pass_end_ns = 0, g_warm_arm_t0_ns = 0;

void warm_reset_locked() {
  g_warm_stats = WarmStats();
  g_warm_census_at_warm = false;
  g_warm_pass_done = g_warm_complete_noted = false;
  g_warm_jobs = g_warm_pass_end_ns = g_warm_arm_t0_ns = 0;
}
std::uint64_t warm_bytes_locked() {
  std::uint64_t bytes = 0;
  g_warm.for_each([&](const auto &entry) { bytes += entry.second.body.coded_bytes(); });
  return bytes;
}
void warm_snapshot_locked() {
  auto &c = warm_counters();
  g_warm_stats.completed = c.done.load(std::memory_order_acquire);
  g_warm_stats.mispredicts = c.mispredicts.load(std::memory_order_relaxed);
  g_warm_stats.warm_work_us = c.work_ns.load(std::memory_order_relaxed) / 1000;
  g_warm_stats.held_entries = g_warm.size();
  g_warm_stats.warm_balanced = warm_balanced(g_warm_stats);
}

// A builtin value (String, Array, Dictionary, a packed array, Variant): default-constructed through
// the engine's own constructor and destroyed through its destructor.
struct Builtin {
  GDExtensionVariantType type;
  alignas(16) unsigned char data[32] = {};
  explicit Builtin(GDExtensionVariantType t) : type(t) {
    const GDExtensionPtrConstructor ctor = g_iface.variant_get_ptr_constructor(type, 0);
    if (ctor != nullptr) {
      ctor(data, nullptr);
    }
  }
  Builtin(const Builtin &) = delete;
  Builtin &operator=(const Builtin &) = delete;
  ~Builtin() {
    const GDExtensionPtrDestructor dtor = g_iface.variant_get_ptr_destructor(type);
    if (dtor != nullptr) {
      dtor(data);
    }
  }
  void *ptr() { return data; }
};

// A String built from UTF-8 (string_new_with_utf8_chars constructs in place).
struct OwnedString {
  alignas(8) unsigned char data[8] = {};
  explicit OwnedString(const std::string &text) {
    g_iface.string_new_with_utf8_chars(data, text.c_str());
  }
  OwnedString(const OwnedString &) = delete;
  OwnedString &operator=(const OwnedString &) = delete;
  ~OwnedString() {
    const GDExtensionPtrDestructor dtor =
        g_iface.variant_get_ptr_destructor(GDEXTENSION_VARIANT_TYPE_STRING);
    if (dtor != nullptr) {
      dtor(data);
    }
  }
};

// A Variant slot (24 bytes; all zero is NIL), destroyed through variant_destroy.
struct VariantSlot {
  alignas(8) unsigned char data[24] = {};
  TextureProof texture_proof = TextureProof::Unknown;
  VariantSlot() = default;
  VariantSlot(const VariantSlot &) = delete;
  VariantSlot &operator=(const VariantSlot &) = delete;
  ~VariantSlot() { g_iface.variant_destroy(data); }
  GDExtensionVariantType type() const {
    return g_iface.variant_get_type(const_cast<unsigned char *>(data));
  }
};

// ------------------------------------------------------------------ VS2: the viewport walk

bool vp_bool(VpBindId id, void *instance) {
  std::uint8_t out = 0;
  vp_ptrcall(id, instance, nullptr, &out);
  return out != 0;
}

std::int64_t vp_int(VpBindId id, void *instance) {
  std::int64_t out = 0;
  vp_ptrcall(id, instance, nullptr, &out);
  return out;
}

rs2::Xform vp_xform(VpBindId id, void *instance) {
  alignas(16) float raw[8] = {};
  vp_ptrcall(id, instance, nullptr, raw);
  return {raw[0], raw[1], raw[2], raw[3], raw[4], raw[5]};
}

// The viewport a visible embedded Window registers with (Window::get_embedder, window.cpp:1358-1378:
// the first viewport up the chain that embeds subwindows); its _sub_window_register re-parents the
// window's viewport there (viewport.cpp:323), after Viewport's enter-tree parented it to the
// enclosing one. `fallback` when none is found.
std::uint64_t embedder_rid(void *window, std::uint64_t fallback) {
  void *parent = get_object(kNodeGetParent, window);
  void *vp = parent != nullptr ? get_object(kNodeGetViewport, parent) : nullptr;
  for (int guard = 0; vp != nullptr && guard < 256; ++guard) {
    if (vp_bool(kVpIsEmbeddingSubwindows, vp)) {
      return get_rid(kViewportGetViewportRid, vp);
    }
    void *up = get_object(kNodeGetParent, vp);
    vp = up != nullptr ? get_object(kNodeGetViewport, up) : nullptr;
  }
  return fallback;
}

// The RS state a hooked capture would hold for one non-root viewport (Q4). Sources and why:
// - active: SubViewport sends viewport_set_active(true) on entering the tree and false on leaving
//   (viewport.cpp:5533-5547), independent of its update mode; a Window sends its visibility on
//   entering (window.cpp:1563) and on every visibility change (:981), false on leaving (:1646).
//   The walk only meets nodes inside the tree, so: SubViewport true, Window is_visible().
// - update mode: what the last viewport_set_update_mode declared. A SubViewport: its own
//   get_update_mode (SubViewport::set_update_mode sends it unchanged, viewport.cpp:5466; scene and RS
//   enums share values) -- not the RS getter, which on a rendered host reads Godot's post-draw
//   Once -> Disabled flip (renderer_viewport.cpp:911-913) that no hook sees. A Window sets its mode
//   internally (window.cpp:689/727/948/952/1516/1541), never Once: the RS getter.
//   (A deviation from Q4, which names the RS getter for both.)
// - size: SubViewport.get_size; a Window's viewport is sized 0x0 while not visible (window.cpp
//   _update_window_size's `allocate`), else Window.get_size.
// - clear mode: SubViewport.get_clear_mode (scene and RS enums share values); Window: always.
// - parent: the enclosing viewport, or a visible embedded Window's embedder.
// - default filter/repeat: the scene enums mapped as Viewport::set_default_canvas_item_texture_*
//   does (viewport.cpp:3911-3926) to the RS values the hooks would carry.
// - global transform: get_final_transform (stretch * global canvas), what
//   Viewport::_update_global_transform sends (viewport.cpp:1242-1246): a SubViewport with a 2D size
//   override has a non-identity stretch.
// - renders_3d (D9): a current Camera3D, 3D not disabled, and the World3D scenario holds an
//   instance (the hooks' instance_set_scenario count, kept in standby too).
AdoptedSurface read_viewport(void *vp, std::uint64_t enclosing, const Tags &tags) {
  AdoptedSurface s;
  s.rid = get_rid(kViewportGetViewportRid, vp);
  if (s.rid == 0) {
    return s;
  }
  s.parent = enclosing;
  void *rs_singleton = singleton_object("RenderingServer");
  std::int32_t size[2] = {0, 0};
  void *sub = as(vp, tags.sub_viewport);
  void *window = sub == nullptr ? as(vp, tags.window) : nullptr;
  if (sub == nullptr && rs_singleton != nullptr) {
    const GDExtensionConstTypePtr args[1] = {&s.rid};
    std::int64_t mode = 2;
    vp_ptrcall(kVpRsGetUpdateMode, rs_singleton, args, &mode);
    s.update_mode = static_cast<std::int32_t>(mode);
  }
  // A rendered host's render target, recorded by the registry at viewport_get_texture (standby
  // included); the dummy's is always 0.
  rs::registry_viewport_texture(s.rid, &s.render_target);
  if (sub != nullptr) {
    s.active = true;
    s.update_mode = static_cast<std::int32_t>(vp_int(kVpSubGetUpdateMode, sub));
    vp_ptrcall(kVpSubGetSize, sub, nullptr, size);
    s.clear_mode = static_cast<std::int32_t>(vp_int(kVpSubGetClearMode, sub));
  } else if (window != nullptr) {
    s.active = vp_bool(kVpWindowIsVisible, window);
    if (s.active) {
      vp_ptrcall(kVpWindowGetSize, window, nullptr, size);
      if (vp_bool(kVpWindowIsEmbedded, window)) {
        s.parent = embedder_rid(window, enclosing);
      }
    }
    s.clear_mode = 0;
  } else {
    s.active = true;  // no other Viewport subclass in 4.5.1
  }
  s.width = size[0];
  s.height = size[1];
  s.transparent = vp_bool(kVpHasTransparentBg, vp);
  s.disable_3d = vp_bool(kVpIs3dDisabled, vp);
  s.canvas_cull_mask = static_cast<std::uint32_t>(vp_int(kVpGetCanvasCullMask, vp));
  static const std::int32_t kRsFilter[] = {1, 2, 4, 3};  // NEAREST, LINEAR, LINEAR_MIP, NEAREST_MIP
  static const std::int32_t kRsRepeat[] = {1, 2, 3};     // DISABLED, ENABLED, MIRROR
  const std::int64_t filter = vp_int(kVpGetDefaultFilter, vp);
  const std::int64_t repeat = vp_int(kVpGetDefaultRepeat, vp);
  s.default_filter = filter >= 0 && filter < 4 ? kRsFilter[filter] : 2;
  s.default_repeat = repeat >= 0 && repeat < 3 ? kRsRepeat[repeat] : 1;
  s.snap_transforms = vp_bool(kVpSnapTransforms, vp);
  s.snap_vertices = vp_bool(kVpSnapVertices, vp);
  s.canvas_xform = vp_xform(kVpGetCanvasTransform, vp);
  s.global_xform = vp_xform(kVpGetFinalTransform, vp);
  s.hdr_2d = vp_bool(kVpIsUsingHdr2d, vp);
  s.msaa_2d = static_cast<std::int32_t>(vp_int(kVpGetMsaa2d, vp));
  s.world_canvas = world_canvas_of(vp);
  void *camera = nullptr;
  vp_ptrcall(kVpGetCamera3d, vp, nullptr, &camera);
  s.has_camera = camera != nullptr;
  if (rs_singleton != nullptr) {
    RefHolder world;
    if (world.call(g_vp_bind[kVpFindWorld3d], vp) && world.object() != nullptr) {
      vp_ptrcall(kVpWorld3dGetScenario, world.object(), nullptr, &s.scenario);
    }
  }
  if (camera != nullptr && !s.disable_3d && rs_singleton != nullptr) {
    // The hooks' own instance_set_scenario count (standby included), the mirror's rule: the
    // server's instances_cull_aabb cannot answer on a headless host, whose instance AABBs only a
    // draw would update. The mirror was seeded with the same membership at the arm
    // (hooks_seed_mirror_scenarios), so it keeps answering for this scenario afterwards.
    s.renders_3d = hooks_scenario_has_instance(s.scenario);
  }
  RefHolder texture;
  if (texture.call(g_vp_bind[kVpGetTexture], vp) && texture.object() != nullptr) {
    s.default_proxy = get_rid(kResourceGetRid, texture.object());
  }
  return s;
}

std::string utf8_of(const void *string) {
  const GDExtensionInt n = g_iface.string_to_utf8_chars(string, nullptr, 0);
  if (n <= 0) {
    return std::string();
  }
  std::string out(static_cast<std::size_t>(n), '\0');
  g_iface.string_to_utf8_chars(string, &out[0], n);
  return out;
}

// Gather plain evidence before taking the adoption lock. Path reads and reference drops may
// call the engine, so the registry reference never survives into the stored record.
RefusalRecord refusal_record(std::uint64_t rid, const char *reason) {
  RegistryRefusalFacts facts;
  registry_refusal_facts(rid, &facts);
  RefusalRecord record;
  record.rid = rid;
  record.frame = hooks_current_frame();
  record.reason = reason;
  record.registered = facts.registered;
  if (facts.registered) {
    const auto &r = facts.record;
    record.kind = registry_kind_name(r.kind);
    record.width = r.facts.width;
    record.height = r.facts.height;
    record.format = r.facts.format;
    record.mipmaps = r.facts.mipmaps;
    record.facts_known = r.facts.known;
    record.updated = r.updated;
    record.released = r.released;
    record.edited = r.edited;
    record.held = r.held;
    record.has_path = static_cast<bool>(r.path);
    if (r.path) record.path = utf8_of(r.path.get());
  }
  record.offmain_seen = facts.offmain_seen;
  record.has_skip = facts.has_skip;
  record.last_skip = facts.last_skip;
  return record;
}

GDExtensionPtrBuiltInMethod g_array_size = nullptr;
std::int64_t array_size(void *array) {
  auto &size = g_array_size;
  if (size == nullptr) {
    StringName name("size");
    size = g_iface.variant_get_ptr_builtin_method(GDEXTENSION_VARIANT_TYPE_ARRAY, name.ptr(),
                                                   3173160232LL);
  }
  std::int64_t out = 0;
  if (size != nullptr) {
    size(array, nullptr, &out, 0);
  }
  return out;
}

// Element `i` of an Array converted to a concrete type (false when the element is not `type`).
template <typename T>
bool array_element(void *array, std::int64_t i, GDExtensionVariantType type, T *out) {
  void *variant = g_iface.array_operator_index_const(array, i);
  if (variant == nullptr || g_iface.variant_get_type(variant) != type) {
    return false;
  }
  const GDExtensionTypeFromVariantConstructorFunc ctor =
      g_iface.get_variant_to_type_constructor(type);
  if (ctor == nullptr) {
    return false;
  }
  ctor(out, variant);
  return true;
}

std::vector<std::uint64_t> rids_of_font(void *font) {
  std::vector<std::uint64_t> out;
  Builtin array(GDEXTENSION_VARIANT_TYPE_ARRAY);
  ptrcall(kFontGetRids, font, nullptr, array.ptr());
  const std::int64_t n = array_size(array.ptr());
  for (std::int64_t i = 0; i < n; ++i) {
    std::uint64_t rid = 0;
    if (array_element(array.ptr(), i, GDEXTENSION_VARIANT_TYPE_RID, &rid) && rid != 0) {
      out.push_back(rid);
    }
  }
  return out;
}

void *text_server(RefSlot *holder) {
  void *manager = singleton_object("TextServerManager");
  if (manager == nullptr) {
    return nullptr;
  }
  ptrcall(kTsmGetPrimaryInterface, manager, nullptr, &holder->slot);
  return holder->object();
}

struct ImageShape {
  std::int64_t width = -1, height = -1, format = -1;
  bool mipmaps = false;
  const std::uint8_t *data = nullptr;
  std::int64_t level0_bytes = -1;
};

ImageShape shape_of(void *image) {
  ImageShape out;
  if (image == nullptr) {
    return out;
  }
  out.width = get_int(kImageGetWidth, image);
  out.height = get_int(kImageGetHeight, image);
  out.format = get_int(kImageGetFormat, image);
  out.mipmaps = get_bool(kImageHasMipmaps, image);
  out.data = g_iface.image_ptr(image);
  out.level0_bytes = expected_data_bytes(out.format, out.width, out.height, false);
  return out;
}

// D7's page test, without touching the page: the dummy's creation copy `c` is a page state the
// current page `i` grew from (glyphs are only ever added to a shelf atlas), so every non-zero byte
// of `c` equals `i`'s and `c` is not blank. Only a page that passes is confirmed by RID.
bool page_consistent(const ImageShape &c, const ImageShape &i) {
  if (c.width != i.width || c.height != i.height || c.format != i.format ||
      c.mipmaps != i.mipmaps || c.data == nullptr || i.data == nullptr || c.level0_bytes <= 0 ||
      c.level0_bytes != i.level0_bytes) {
    return false;
  }
  bool any = false;
  for (std::int64_t k = 0; k < c.level0_bytes; ++k) {
    if (c.data[k] != 0) {
      any = true;
      if (c.data[k] != i.data[k]) {
        return false;
      }
    }
  }
  return any;
}

// Directory handles survive listing batches; cached Resource references never survive a slice.
struct CensusListing {
  RefSlot ref;
  bool begun = false;
  ~CensusListing() {
    if (begun) ptrcall(kDirEnd, ref.object(), nullptr, nullptr);
  }
};
// Sixteen entries limit indivisible listing work between frame-deadline checks.
constexpr std::uint32_t kCensusListingBatch = 16;
struct CensusDirectory {
  std::string path;
  int depth = 0;
  bool listed = false;
  std::vector<std::string> names;
  std::size_t cursor = 0;
  std::unique_ptr<CensusListing> listing;
};
struct CensusWalk {
  enum Phase { Themes, Directories, Glyphs, Done } phase = Themes;
  Census result;
  int theme = 0;
  void *loader = nullptr, *font_tag = nullptr, *ctex_tag = nullptr, *canvas_tag = nullptr;
  std::vector<CensusDirectory> stack;
  std::vector<std::uint64_t> fonts;
  std::unordered_set<std::uint64_t> seen;
  std::size_t font = 0;
  std::unique_ptr<Builtin> sizes;
  std::int64_t size = 0, page = 0, pages = 0;
  std::int32_t key[2] = {0, 0};
  std::uint64_t elapsed_ns = 0, slices = 0;
  std::uint64_t slice_max_ns = 0, unit_max_ns = 0;
  std::string unit_max_kind, unit_max_path;
  std::uint32_t unit_max_entries = 0;
  std::uint32_t imported_hits = 0;
  bool listing_ready = false, resumable = false;
  std::unordered_set<std::string> extensions;
};
CensusWalk g_census_walk;
std::atomic<bool> g_census_wanted{false};

void census_font(std::uint64_t rid) {
  if (g_census_walk.seen.insert(rid).second) g_census_walk.fonts.push_back(rid);
}

void census_path(void *loader, const std::string &path) {
  const auto &walk = g_census_walk;
  void *font_tag = walk.font_tag, *ctex_tag = walk.ctex_tag, *canvas_tag = walk.canvas_tag;
  g_census_walk.result.paths.push_back({path, CensusKind::Unknown});
  auto &entry = g_census_walk.result.paths.back();
  OwnedString arg(path);
  const GDExtensionConstTypePtr args[1] = {arg.data};
  std::uint8_t cached = 0;
  ptrcall(kLoaderHasCached, loader, args, &cached);
  if (cached == 0) {
    return;
  }
  RefSlot res;
  ptrcall(kLoaderGetCachedRef, loader, args, &res.slot);
  void *object = res.object();
  if (object == nullptr) {
    return;
  }
  if (path.compare(0, std::strlen("res://.godot/imported/"), "res://.godot/imported/") == 0) ++g_census_walk.imported_hits;
  entry.kind = CensusKind::Other;
  if (g_iface.object_cast_to(object, font_tag) != nullptr) {
    entry.kind = CensusKind::Font;
    for (std::uint64_t rid : rids_of_font(object)) {
      census_font(rid);
    }
  } else if (g_iface.object_cast_to(object, ctex_tag) != nullptr) {
    entry.kind = CensusKind::Compressed;
    g_census_walk.result.compressed[get_rid(kResourceGetRid, object)] = path;
  } else if (canvas_tag != nullptr && g_iface.object_cast_to(object, canvas_tag) != nullptr) {
    // PM9: a cached CanvasTexture, by its RID and path (re-fetched at adoption).
    entry.kind = CensusKind::Canvas;
    g_census_walk.result.canvas_textures[get_rid(kResourceGetRid, object)] = path;
  }
}

std::vector<std::string> census_strings(void *packed) {
  const unsigned char *cow = nullptr;
  std::memcpy(&cow, static_cast<unsigned char *>(packed) + 8, sizeof(cow));
  std::vector<std::string> out;
  for (std::int64_t i = 0; i < cowdata_size(cow); ++i) out.push_back(utf8_of(cow + i * 8));
  return out;
}

void census_listing_prepare(void *loader) {
  auto &walk = g_census_walk;
  walk.listing_ready = true;
  walk.resumable = true;
  for (int i = kLoaderExtensions; i <= kDirNavigational; ++i)
    if (!g_bind[i]) walk.resumable = false;
  g_res_stats.census_listing_mode = walk.resumable ? "resumable" : "list_directory";
  if (!walk.resumable) return;
  // An empty type includes loaders whose handles_type accepts only a concrete Resource
  // subclass (for example CompressedTexture2D). This is list_directory's untyped set.
  OwnedString type("");
  const GDExtensionConstTypePtr args[] = {type.data};
  Builtin extensions(GDEXTENSION_VARIANT_TYPE_PACKED_STRING_ARRAY);
  ptrcall(kLoaderExtensions, loader, args, extensions.ptr());
  for (auto extension : census_strings(extensions.ptr())) {
    if (!extension.empty() && extension.front() == '.') extension.erase(0, 1);
    for (auto &c : extension) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    walk.extensions.insert(std::move(extension));
  }
}

std::uint32_t census_directory(void *loader) {
  auto &walk = g_census_walk;
  auto &stack = walk.stack;
  auto &dir = stack.back();
  if (!dir.listed) {
    if (!walk.listing_ready) census_listing_prepare(loader);
    if (!walk.resumable) {
      Builtin list(GDEXTENSION_VARIANT_TYPE_PACKED_STRING_ARRAY);
      OwnedString arg(dir.path);
      const GDExtensionConstTypePtr args[] = {arg.data};
      ptrcall(kLoaderListDirectory, loader, args, list.ptr());
      dir.names = census_strings(list.ptr());
      dir.listed = true;
      return static_cast<std::uint32_t>(dir.names.size());
    }
    if (!dir.listing) {
      dir.listing = std::make_unique<CensusListing>();
      OwnedString path(dir.path);
      const GDExtensionConstTypePtr args[] = {path.data};
      ptrcall(kDirOpen, nullptr, args, &dir.listing->ref.slot);
      if (!dir.listing->ref.object()) {
        dir.listing.reset();
        dir.listed = true;
        return 0;
      }
      // ResourceLoader uses raw get_next, including hidden entries. The public bind
      // filters them, so enable both flags and skip navigation explicitly below.
      const std::uint8_t yes = 1;
      const GDExtensionConstTypePtr flags[] = {&yes};
      ptrcall(kDirHidden, dir.listing->ref.object(), flags, nullptr);
      ptrcall(kDirNavigational, dir.listing->ref.object(), flags, nullptr);
      std::int64_t error = 0;
      ptrcall(kDirBegin, dir.listing->ref.object(), nullptr, &error);
      if (error != 0) {
        dir.listing.reset();
        dir.listed = true;
        return 0;
      }
      dir.listing->begun = true;
    }
    std::uint32_t entries = 0;
    for (; entries < kCensusListingBatch; ++entries) {
      Builtin value(GDEXTENSION_VARIANT_TYPE_STRING);
      ptrcall(kDirNext, dir.listing->ref.object(), nullptr, value.ptr());
      auto name = utf8_of(value.ptr());
      if (name.empty()) {
        dir.listing.reset();
        std::sort(dir.names.begin(), dir.names.end());
        dir.names.erase(std::unique(dir.names.begin(), dir.names.end()), dir.names.end());
        dir.listed = true;
        break;
      }
      if (get_bool(kDirIsDir, dir.listing->ref.object())) {
        if (name != "." && name != "..") dir.names.push_back(name + "/");
        continue;
      }
      const auto ends = [&](const char *suffix) {
        const auto n = std::strlen(suffix);
        return name.size() >= n && name.compare(name.size() - n, n, suffix) == 0;
      };
      // The importer recognizes any existing .import sidecar, even for an unknown
      // extension. Seeing that sidecar supplies its resource name without an exists call.
      const bool imported = ends(".import");
      if (imported || ends(".remap") || ends(".uid")) name.resize(name.rfind('.'));
      if (ends(".gdc")) name.replace(name.size() - 4, 4, ".gd");
      auto lower = name;
      for (auto &c : lower) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
      // This iterator assumes each loader's _recognize_path stays within its advertised
      // extensions. Narrowing (for example a subset of .tres) is covered; widening
      // beyond those extensions would lose census paths.
      bool recognized = imported;
      for (auto dot = lower.find('.'); !recognized && dot != std::string::npos;
           dot = lower.find('.', dot + 1))
        recognized = walk.extensions.count(lower.substr(dot + 1)) != 0;
      if (recognized) dir.names.push_back(std::move(name));
    }
    return entries;
  }
  if (dir.cursor == dir.names.size()) {
    stack.pop_back();
    return 0;
  }
  const auto &name = dir.names[dir.cursor++];
  const auto path = dir.path.back() == '/' ? dir.path + name : dir.path + "/" + name;
  if (!name.empty() && name.back() == '/') {
    if (dir.depth < 32) stack.push_back({path, dir.depth + 1, false, {}, 0, {}});
  } else if (walk.result.paths.size() < 200000) {
    census_path(loader, path);
  } else {
    stack.clear();
  }
  return 0;
}

void add_theme_fonts(std::vector<std::uint64_t> *fonts) {
  void *db = singleton_object("ThemeDB");
  if (db == nullptr) {
    return;
  }
  {
    RefSlot font;
    ptrcall(kThemeDbGetFallbackFont, db, nullptr, &font.slot);
    if (font.object() != nullptr) {
      for (std::uint64_t rid : rids_of_font(font.object())) fonts->push_back(rid);
    }
  }
  for (BindId theme_bind : {kThemeDbGetDefaultTheme, kThemeDbGetProjectTheme}) {
    RefSlot theme;
    ptrcall(theme_bind, db, nullptr, &theme.slot);
    if (theme.object() == nullptr) {
      continue;
    }
    RefSlot font;
    ptrcall(kThemeGetDefaultFont, theme.object(), nullptr, &font.slot);
    if (font.object() != nullptr) {
      for (std::uint64_t rid : rids_of_font(font.object())) fonts->push_back(rid);
    }
  }
}

// Caller holds g_res_mutex for this slice only. Even an expired deadline performs one
// unit, so arbitrarily small budgets make progress. Listings yield between entry batches.
bool census_step_locked(std::uint64_t deadline, std::uint64_t (*clock)()) {
  if (g_census.built) return true;
  const auto t0 = clock();
  auto &walk = g_census_walk;
  ++walk.slices;
  RefSlot ts_holder;
  void *ts = nullptr;
  bool ts_resolved = false;
  do {
    const auto unit_t0 = clock();
    const char *unit_kind = nullptr;
    std::string unit_path;
    std::uint32_t unit_entries = 0;
    if (walk.phase == CensusWalk::Themes) {
      unit_kind = "theme";
      void *db = singleton_object("ThemeDB");
      RefSlot font, theme;
      if (db) {
        if (walk.theme == 0) ptrcall(kThemeDbGetFallbackFont, db, nullptr, &font.slot);
        else {
          ptrcall(walk.theme == 1 ? kThemeDbGetDefaultTheme : kThemeDbGetProjectTheme,
                  db, nullptr, &theme.slot);
          if (theme.object()) ptrcall(kThemeGetDefaultFont, theme.object(), nullptr, &font.slot);
        }
        if (font.object()) for (auto rid : rids_of_font(font.object())) census_font(rid);
      }
      if (++walk.theme == 3) {
        walk.loader = singleton_object("ResourceLoader");
        walk.font_tag = Tags::tag("Font");
        walk.ctex_tag = Tags::tag("CompressedTexture2D");
        walk.canvas_tag = Tags::tag("CanvasTexture");
        walk.stack.push_back({"res://", 0, false, {}, 0, {}});
        walk.phase = CensusWalk::Directories;
      }
    } else if (walk.phase == CensusWalk::Directories) {
      if (walk.loader && walk.font_tag && walk.ctex_tag && !walk.stack.empty()) {
        const auto &dir = walk.stack.back();
        if (!dir.listed) {
          unit_kind = "listing";
          unit_path = dir.path;
        } else if (dir.cursor < dir.names.size()) {
          unit_kind = "entry";
          unit_path = dir.path.back() == '/' ? dir.path + dir.names[dir.cursor]
                                           : dir.path + "/" + dir.names[dir.cursor];
        }
        const auto entries = census_directory(walk.loader);
        if (unit_kind && std::strcmp(unit_kind, "listing") == 0) unit_entries = entries;
      } else walk.phase = CensusWalk::Glyphs;
    } else if (walk.phase == CensusWalk::Glyphs) {
      unit_kind = "glyphs";
      if (!ts_resolved) {
        ts = text_server(&ts_holder);
        ts_resolved = true;
      }
      if (!ts || walk.font == walk.fonts.size()) walk.phase = CensusWalk::Done;
      else {
        const auto font = walk.fonts[walk.font];
        if (!walk.sizes) {
          walk.sizes = std::make_unique<Builtin>(GDEXTENSION_VARIANT_TYPE_ARRAY);
          const GDExtensionConstTypePtr args[] = {&font};
          ptrcall(kTsFontGetSizeCacheList, ts, args, walk.sizes->ptr());
        } else if (walk.page < walk.pages) {
          walk.result.pages.push_back({font, {walk.key[0], walk.key[1]}, walk.page++});
        } else if (walk.size < array_size(walk.sizes->ptr())) {
          walk.page = walk.pages = 0;
          if (array_element(walk.sizes->ptr(), walk.size++, GDEXTENSION_VARIANT_TYPE_VECTOR2I,
                            &walk.key)) {
            const GDExtensionConstTypePtr args[] = {&font, walk.key};
            ptrcall(kTsFontGetTextureCount, ts, args, &walk.pages);
          }
        } else {
          walk.sizes.reset();
          walk.size = walk.page = walk.pages = 0;
          ++walk.font;
        }
      }
    } else {
      g_census = std::move(walk.result);
      g_census.built = true;
      g_census.built_this_arm = true;
      g_census.fonts_validated = true;
      g_res_stats.fonts = static_cast<std::uint32_t>(walk.fonts.size());
      g_res_stats.cached_compressed = static_cast<std::uint32_t>(g_census.compressed.size());
      g_res_stats.cache_paths = static_cast<std::uint32_t>(g_census.paths.size());
    }
    const auto unit_ns = clock() - unit_t0;
    if (unit_kind && unit_ns > walk.unit_max_ns) {
      walk.unit_max_ns = unit_ns;
      walk.unit_max_kind = unit_kind;
      walk.unit_max_path = std::move(unit_path);
      walk.unit_max_entries = unit_entries;
    }
  } while (!g_census.built && clock() < deadline);
  const auto slice_ns = clock() - t0;
  walk.elapsed_ns += slice_ns;
  walk.slice_max_ns = std::max(walk.slice_max_ns, slice_ns);
  g_res_stats.census_ns = walk.elapsed_ns;
  g_res_stats.census_slices = walk.slices;
  g_res_stats.census_imported_hits = walk.imported_hits;
  g_res_stats.census_slice_max_ns = walk.slice_max_ns;
  g_res_stats.census_unit_max_ns = walk.unit_max_ns;
  g_res_stats.census_unit_max_kind = walk.unit_max_kind;
  g_res_stats.census_unit_max_path = walk.unit_max_path;
  g_res_stats.census_unit_max_entries = walk.unit_max_entries;
  g_res_stats.census_listing_mode = walk.listing_ready ? (walk.resumable ? "resumable" : "list_directory") : "";
  if (g_census.built) g_census_wanted.store(false, std::memory_order_relaxed);
  return g_census.built;
}

void build_census() { census_step_locked(UINT64_MAX, now_ns); }

// Refresh RID/path identities on demand; cached refs never survive a lookup. A freed resource
// leaves its path in the inventory so a later load at that path can be found without a walk.
void revalidate_census_textures() {
  void *loader = singleton_object("ResourceLoader");
  if (!loader) return;
  std::unordered_map<std::uint64_t, std::string> compressed, canvas;
  for (const auto &entry : g_census.paths) {
    if (entry.kind != CensusKind::Compressed && entry.kind != CensusKind::Canvas) continue;
    OwnedString path(entry.path);
    const GDExtensionConstTypePtr args[] = {path.data};
    std::uint8_t cached = 0;
    ptrcall(kLoaderHasCached, loader, args, &cached);
    if (!cached) continue;
    RefSlot res;
    ptrcall(kLoaderGetCachedRef, loader, args, &res.slot);
    void *object = res.object();
    if (!object) continue;
    void *tag = Tags::tag(entry.kind == CensusKind::Compressed ? "CompressedTexture2D" : "CanvasTexture");
    if (!tag || !as(object, tag)) continue;
    const auto rid = get_rid(kResourceGetRid, object);
    if (rid) (entry.kind == CensusKind::Compressed ? compressed : canvas)[rid] = entry.path;
  }
  g_census.compressed = std::move(compressed);
  g_census.canvas_textures = std::move(canvas);
}

// A resource loaded since the census has a server path even though no texture-create hook
// ran in lean mode. Validate the cached resource at that path by class and RID at reference time.
bool census_compressed_at_reference(std::uint64_t rid) {
  void *loader = singleton_object("ResourceLoader");
  void *server = singleton_object("RenderingServer");
  if (!loader || !server) return false;
  std::string path;
  const auto found = g_census.compressed.find(rid);
  if (found != g_census.compressed.end()) path = found->second;
  else {
    Builtin text(GDEXTENSION_VARIANT_TYPE_STRING);
    const GDExtensionConstTypePtr args[] = {&rid};
    ptrcall(kRsTextureGetPath, server, args, text.ptr());
    path = utf8_of(text.ptr());
  }
  if (path.empty()) return false;
  OwnedString arg(path);
  const GDExtensionConstTypePtr args[] = {arg.data};
  std::uint8_t cached = 0;
  ptrcall(kLoaderHasCached, loader, args, &cached);
  if (!cached) return false;
  RefSlot resource;
  ptrcall(kLoaderGetCachedRef, loader, args, &resource.slot);
  void *object = resource.object();
  void *tag = Tags::tag("CompressedTexture2D");
  if (!object || !tag || !as(object, tag) || get_rid(kResourceGetRid, object) != rid) return false;
  g_census.compressed[rid] = path;
  return true;
}

// Font caches can grow or disappear between arms. Resolve only when an atlas lookup needs them,
// and retain no resource reference across arms; refresh TextServer pages before their first lookup.
void revalidate_census_fonts() {
  if (g_census.fonts_validated) return;
  std::vector<std::uint64_t> fonts;
  add_theme_fonts(&fonts);
  void *loader = singleton_object("ResourceLoader");
  void *font_tag = Tags::tag("Font");
  if (loader && font_tag) {
    for (auto &entry : g_census.paths) {
      if (entry.kind != CensusKind::Font && entry.kind != CensusKind::Unknown) continue;
      OwnedString path(entry.path);
      const GDExtensionConstTypePtr args[] = {path.data};
      std::uint8_t cached = 0;
      ptrcall(kLoaderHasCached, loader, args, &cached);
      if (!cached) continue;
      RefSlot resource;
      ptrcall(kLoaderGetCachedRef, loader, args, &resource.slot);
      void *object = resource.object();
      if (!object) continue;
      if (!as(object, font_tag)) continue;
      entry.kind = CensusKind::Font;
      const auto rids = rids_of_font(object);
      fonts.insert(fonts.end(), rids.begin(), rids.end());
    }
  }
  std::sort(fonts.begin(), fonts.end());
  fonts.erase(std::unique(fonts.begin(), fonts.end()), fonts.end());
  g_census.pages.clear();
  RefSlot ts_holder;
  void *ts = text_server(&ts_holder);
  if (ts) for (const auto font : fonts) {
    Builtin sizes(GDEXTENSION_VARIANT_TYPE_ARRAY);
    const GDExtensionConstTypePtr a1[] = {&font};
    ptrcall(kTsFontGetSizeCacheList, ts, a1, sizes.ptr());
    for (std::int64_t i = 0; i < array_size(sizes.ptr()); ++i) {
      std::int32_t size[2] = {};
      if (!array_element(sizes.ptr(), i, GDEXTENSION_VARIANT_TYPE_VECTOR2I, &size)) continue;
      const GDExtensionConstTypePtr a2[] = {&font, size};
      std::int64_t count = 0;
      ptrcall(kTsFontGetTextureCount, ts, a2, &count);
      for (std::int64_t page = 0; page < count; ++page)
        g_census.pages.push_back({font, {size[0], size[1]}, page});
    }
  }
  g_census.fonts_validated = true;
}

// The page `rid` is, confirmed through the TextServer (font_get_glyph_texture_rid of a glyph on
// it), or false. `creation` is the dummy's copy; `*current` receives the page's current image.
bool find_atlas_page(void *ts, std::uint64_t rid, const ImageShape &creation, RefSlot *current) {
  revalidate_census_fonts();
  for (const FontPage &fp : g_census.pages) {
    RefSlot page_image;
    const GDExtensionConstTypePtr a3[3] = {&fp.font, fp.size, &fp.page};
    ptrcall(kTsFontGetTextureImage, ts, a3, &page_image.slot);
    if (!page_consistent(creation, shape_of(page_image.object()))) {
      continue;
    }
    // A glyph on that page (font_get_glyph_list is the cache's glyph map).
    Builtin glyphs(GDEXTENSION_VARIANT_TYPE_PACKED_INT32_ARRAY);
    const GDExtensionConstTypePtr a2[2] = {&fp.font, fp.size};
    ptrcall(kTsFontGetGlyphList, ts, a2, glyphs.ptr());
    const std::int32_t *cow = nullptr;
    std::memcpy(&cow, glyphs.data + 8, sizeof(cow));
    const std::int64_t count = cowdata_size(cow);
    for (std::int64_t g = 0; g < count; ++g) {
      const std::int64_t glyph = cow[g];
      const GDExtensionConstTypePtr ag[3] = {&fp.font, fp.size, &glyph};
      std::int64_t idx = -1;
      ptrcall(kTsFontGetGlyphTextureIdx, ts, ag, &idx);
      if (idx != fp.page) {
        continue;
      }
      std::uint64_t page_rid = 0;
      ptrcall(kTsFontGetGlyphTextureRid, ts, ag, &page_rid);
      if (page_rid != rid) {
        break;  // this page is another texture; keep looking
      }
      ptrcall(kTsFontGetTextureImage, ts, a3, &current->slot);
      return current->object() != nullptr;
    }
  }
  return false;
}

rs2::AdoptedContent declared(rs2::AdoptedContent honest) {
  return fault() == AdoptFault::ClaimCurrent ? rs2::AdoptedContent::Current : honest;
}

void materialize_texture(std::uint64_t rid, TextureProof proof = TextureProof::Unknown);  // forward
void *node_of(std::uint64_t item_rid);  // forward (defined in the G8m section, below)

// PM9: read a cached CanvasTexture resource's channels and register the adopted entry, as
// canvas_texture_create + set_channel + set_filter + set_repeat would have (the residual path,
// adopt_canvas_texture_locked_out). `canvas` is the CanvasTexture resource object.
bool adopt_canvas_texture_resource(void *canvas, std::uint64_t rid) {
  std::uint64_t diffuse = 0;
  std::uint64_t normal = 0;
  std::uint64_t specular = 0;
  TextureProof diffuse_2d = TextureProof::Unknown, normal_2d = TextureProof::Unknown,
      specular_2d = TextureProof::Unknown;
  {
    RefSlot slot;
    ptrcall(kCtexGetDiffuseTexture, canvas, nullptr, &slot.slot);
    if (slot.object() != nullptr) {
      diffuse = get_rid(kResourceGetRid, slot.object());
      diffuse_2d = texture_resource_proof(slot.object(), diffuse);
    }
  }
  {
    RefSlot slot;
    ptrcall(kCtexGetNormalTexture, canvas, nullptr, &slot.slot);
    if (slot.object() != nullptr) {
      normal = get_rid(kResourceGetRid, slot.object());
      normal_2d = texture_resource_proof(slot.object(), normal);
    }
  }
  {
    RefSlot slot;
    ptrcall(kCtexGetSpecularTexture, canvas, nullptr, &slot.slot);
    if (slot.object() != nullptr) {
      specular = get_rid(kResourceGetRid, slot.object());
      specular_2d = texture_resource_proof(slot.object(), specular);
    }
  }
  std::int64_t filter = 0;
  std::int64_t repeat = 0;
  ptrcall(kCtexGetTextureFilter, canvas, nullptr, &filter);
  ptrcall(kCtexGetTextureRepeat, canvas, nullptr, &repeat);
  // The channel textures are adopted first (a canvas texture's diffuse must be a known texture);
  // one the mirror knows or this stream refused is not read back again (CanvasTextures share
  // atlas pages).
  materialize_texture(diffuse, diffuse_2d);
  materialize_texture(normal, normal_2d);
  materialize_texture(specular, specular_2d);
  if (stage_pending(diffuse) || stage_pending(normal) || stage_pending(specular)) {
    stage_queue(rid);
    return false;
  }
  return hooks_adopt_canvas_texture(rid, diffuse, normal, specular, static_cast<std::int32_t>(filter),
                                    static_cast<std::int32_t>(repeat));
}

// PM9 (late-arm canvas texture adoption), the residual path only since LAR1 (design Q3): a
// CanvasTexture the registry never saw created (it predates the extension's load) whose channels
// are read from its resource, found in the resource cache by the census. The channel textures are
// adopted through G8r first, then the canvas texture entry is registered.
bool adopt_canvas_texture_locked_out(std::uint64_t rid) {
  std::string path;
  {
    std::lock_guard<std::mutex> lock(g_res_mutex);
    const auto it = g_census.canvas_textures.find(rid);
    if (it == g_census.canvas_textures.end()) {
      return false;
    }
    path = it->second;
  }
  void *loader = singleton_object("ResourceLoader");
  if (loader == nullptr) {
    return false;
  }
  RefSlot res;
  {
    OwnedString arg(path);
    const GDExtensionConstTypePtr args[1] = {arg.data};
    ptrcall(kLoaderGetCachedRef, loader, args, &res.slot);
  }
  void *canvas = res.object();
  void *ct_tag = Tags::tag("CanvasTexture");
  // As the node path: the cached resource at the census path must still be this CanvasTexture
  // (the path may have been re-cached by another resource since the census).
  if (canvas == nullptr || ct_tag == nullptr || as(canvas, ct_tag) == nullptr ||
      get_rid(kResourceGetRid, canvas) != rid) {
    return false;
  }
  return adopt_canvas_texture_resource(canvas, rid);
}

// Renderer storage is consulted only for a first reference to an unknown RID. The resolver
// caches bindings until the next arm or detach; channel images follow the normal adoption path.
bool adopt_canvas_texture_resolved(std::uint64_t rid) {
  CanvasTextureChannels c;
#ifdef GRC_ADOPT_TEST
  if (!adopt_test_canvas_texture_resolve(rid, &c)) return false;
#else
  if (!canvas_texture_resolve(rid, &c)) return false;
#endif
  materialize_texture(c.diffuse);
  materialize_texture(c.normal);
  materialize_texture(c.specular);
  // A pending channel is a dependency, not a refusal. Retry the wrapper through the same
  // frame drain so its original draw can recover after all channel textures are known.
  if (stage_pending(c.diffuse) || stage_pending(c.normal) || stage_pending(c.specular)) {
    // Setters cannot update a wrapper until it is known. Re-read storage on the retry so a
    // channel or sampling change during these frame drains survives adoption.
#ifdef GRC_ADOPT_TEST
    adopt_test_canvas_texture_forget(rid);
#else
    canvas_texture_resolver_forget(rid);
#endif
    stage_queue(rid);
    return false;
  }
  if (!mirror_instance().knows_texture(c.diffuse) || is_refused(c.diffuse)) return false;
  return hooks_adopt_canvas_texture(rid, c.diffuse, c.normal, c.specular, c.filter, c.repeat);
}

// LAR1 (design R4, M8 generalized): a registered CanvasTexture -- one whose canvas_texture_create
// the hooks saw, before or after the arm -- adopted from the registry's recorded channels, filter
// and repeat, its channel textures first. No getter runs on the CanvasTexture RID itself (it has
// none, and the kind is the registry's, not inferred from texture_2d_get's empty answer). Refused,
// typed `canvas-empty`, when no diffuse was ever set: a CanvasTexture with no diffuse has nothing
// to draw from, so there is nothing to adopt. Main thread (the channel read-backs).
void adopt_canvas_texture_registered(std::uint64_t rid, const rs::RegistryCanvasTexture &c) {
  auto record = refusal_record(rid, "canvas-empty");
  const std::uint64_t t0 = now_ns();
  bool adopted = false;
  if (c.diffuse_set && c.diffuse != 0) {
    materialize_texture(c.diffuse);
    materialize_texture(c.normal);
    materialize_texture(c.specular);
    if (stage_pending(c.diffuse) || stage_pending(c.normal) || stage_pending(c.specular)) {
      stage_queue(rid);
      return;
    }
    adopted = hooks_adopt_canvas_texture(rid, c.diffuse, c.normal, c.specular, c.filter, c.repeat);
  }
  std::lock_guard<std::mutex> lock(g_res_mutex);
  if (adopted) {
    ++g_res_stats.textures;
    ++g_res_stats.textures_canvas;
    ++g_res_stats.canvas_registry;
  } else if (refuse_locked(rid, Refusal::Texture)) {
    ++g_res_stats.textures_refused;
    record_refusal_locked(std::move(record));
    if (!c.diffuse_set || c.diffuse == 0) {
      ++g_res_stats.refused_canvas_empty;
    }
  }
  g_res_stats.lookup_ns += now_ns() - t0;
}

// Reload-only binds are optional: their absence refuses candidates, never adoption itself.
enum ReloadBind { kReloadLoad, kReloadLoadPath, kReloadWidth, kReloadHeight,
                  kReloadSetData, kReloadDataSize, kReloadBindCount };
const BindSpec kReloadBinds[kReloadBindCount] = {
    {"ResourceLoader", "load", 3358495409LL},
    {"CompressedTexture2D", "get_load_path", 201670096LL},
    {"Texture2D", "get_width", 3905245786LL},
    {"Texture2D", "get_height", 3905245786LL},
    {"Image", "set_data", 2740482212LL},
    {"Image", "get_data_size", 3905245786LL},
};
GDExtensionMethodBindPtr g_reload_bind[kReloadBindCount] = {};
GDExtensionPtrConstructor g_reload_bytes_new = nullptr;
GDExtensionPtrBuiltInMethod g_reload_bytes_resize = nullptr;
GDExtensionInterfacePackedByteArrayOperatorIndex g_reload_bytes_index = nullptr;

bool reload_binds_ready() {
  if (!adopt_binds_ready(nullptr)) return false;
  for (int i = 0; i < kReloadBindCount; ++i) {
    if (!g_reload_bind[i]) g_reload_bind[i] = method_bind(
        kReloadBinds[i].cls, kReloadBinds[i].method, kReloadBinds[i].hash);
  }
  g_reload_bytes_new = g_iface.variant_get_ptr_constructor(GDEXTENSION_VARIANT_TYPE_PACKED_BYTE_ARRAY, 0);
  StringName resize("resize");
  g_reload_bytes_resize = g_iface.variant_get_ptr_builtin_method(
      GDEXTENSION_VARIANT_TYPE_PACKED_BYTE_ARRAY, resize.ptr(), 848867239LL);
  if (g_iface.get_proc_address) g_reload_bytes_index =
      reinterpret_cast<GDExtensionInterfacePackedByteArrayOperatorIndex>(
          g_iface.get_proc_address("packed_byte_array_operator_index"));
  for (const auto bind : g_reload_bind) if (!bind) return false;
  return g_reload_bytes_new && g_reload_bytes_resize && g_reload_bytes_index;
}

Shape reload_shape(const ImageShape &s) { return {s.width, s.height, s.format, s.mipmaps}; }

void reload_refuse(ReloadEntry entry, ReloadRefusal code, const std::string &why = {}) {
  auto record = refusal_record(entry.rid, reload_refusal_name(code));
  std::lock_guard<std::mutex> lock(g_res_mutex);
  if (!refuse_locked(entry.rid, Refusal::Texture)) return;
  record_refusal_locked(std::move(record));
  ++g_res_stats.textures_refused;
  auto &r = g_reload_stats.refused;
  switch (code) {
    case ReloadRefusal::UnsafeEdited: ++r.reload_unsafe; break;
    case ReloadRefusal::NoPath: ++r.released_no_path; break;
    case ReloadRefusal::Mismatch: ++r.reload_mismatch; break;
    case ReloadRefusal::Failed: ++r.reload_failed; break;
    case ReloadRefusal::EvictedUnverifiable: ++r.evicted_unverifiable; break;
    case ReloadRefusal::EvictedMidArm: ++r.evicted_mid_arm; break;
  }
  entry.code = code;
  entry.why = why;
  if (g_reload_entries.size() < kReloadEntryCap) g_reload_entries.push_back(std::move(entry));
  else ++g_reload_entries_dropped;
}

// The temporary resource dies while its RID is still suppressed; its Image survives the scope.
void reload_one(ReloadEntry entry, const void *path, bool check_mipmaps, bool check_format) {
  if (!hooks_reload_scope_begin()) {
    {
      std::lock_guard<std::mutex> lock(g_res_mutex);
      ++g_reload_stats.scope_anomalies;
    }
    reload_refuse(std::move(entry), ReloadRefusal::UnsafeEdited, "nested");
    return;
  }
  auto image = std::make_unique<RefSlot>();
  bool loaded_resource = false;
  std::uint64_t temp = 0;
  {
    RefSlot res;
    OwnedString hint("");
    const std::int64_t cache_mode = 0;
    const GDExtensionConstTypePtr args[] = {path, hint.data, &cache_mode};
    void *loader = singleton_object("ResourceLoader");
    if (loader) g_iface.object_method_bind_ptrcall(g_reload_bind[kReloadLoad], loader, args, &res.slot);
    loaded_resource = res.object() != nullptr;
    if (loaded_resource) temp = get_rid(kResourceGetRid, res.object());
    void *server = singleton_object("RenderingServer");
    if (temp && server) {
      const GDExtensionConstTypePtr image_args[] = {&temp};
      ptrcall(kRsTexture2dGet, server, image_args, &image->slot);
    }
  }
  ReloadScopeCounts counts;
  hooks_reload_scope_end(&counts);
  {
    std::lock_guard<std::mutex> lock(g_res_mutex);
    if (counts.frees != counts.creates) ++g_reload_stats.temp_outlived;
  }
  if (!loaded_resource || !temp || !image->object()) {
    reload_refuse(std::move(entry), ReloadRefusal::Failed,
                  !loaded_resource ? "load-null" : !temp ? "no-rid" : "no-image");
    return;
  }
  if (counts.creates != 1 || counts.extra != 0) {
    {
      std::lock_guard<std::mutex> lock(g_res_mutex);
      ++g_reload_stats.scope_anomalies;
    }
    const auto why = "scope-creates=" + std::to_string(counts.creates);
    reload_refuse(std::move(entry), ReloadRefusal::UnsafeEdited, why);
    return;
  }
  entry.loaded = reload_shape(shape_of(image->object()));
  const bool skip_verify = fault() == AdoptFault::ReloadSkipVerify;
  if (skip_verify) {
    std::lock_guard<std::mutex> lock(g_res_mutex);
    ++g_reload_stats.verify_skipped;
  } else if (!reload_verify(*entry.loaded, entry.record, check_mipmaps, check_format)) {
    reload_refuse(std::move(entry), ReloadRefusal::Mismatch);
    return;
  }
  const auto &shape = *entry.loaded;
  auto bytes = expected_data_bytes(shape.format, shape.width, shape.height, shape.mipmaps);
  if (bytes < 0) bytes = vram_data_bytes(shape.format, shape.width, shape.height, shape.mipmaps);
  std::lock_guard<std::mutex> lock(g_res_mutex);
  if (entry.cause == ReloadCause::Residual) {
    ++g_reload_stats.candidates.residual_formats[image_format_name(shape.format)];
    entry.record.format = shape.format;
    entry.record.mipmaps = shape.mipmaps;
  }
  g_reload_sources[entry.rid] = std::move(image);
  if (bytes > 0) g_reload_stats.held_bytes += bytes;
  ++g_reload_stats.reloaded;
  if (g_reload_entries.size() < kReloadEntryCap) g_reload_entries.push_back(std::move(entry));
  else ++g_reload_entries_dropped;
}

// The texture family's read-back for a RID the registry does not hold as a CanvasTexture: a
// registered 2D texture (its getter is the payload) or any unregistered RID (the residual path,
// design Q3). LAR6 (design R4, Q4 M3): a registered texture whose `updated` bit is clear was never
// changed since its create, so the getter's creation copy IS its content: `current`, provably,
// with no census and no TextServer read. Anything updated (an ImageTexture.update, a glyph page
// growing, a texture_replace) keeps G8r's rule: an atlas page or a cached compressed texture is
// current, anything else creation. Rendered attach slices the census before dependent textures
// drain; direct callers retain lazy one-shot construction when such a texture needs it.
// GL, main thread: the drawing node's `texture` property is the Resource the draw names when it
// is a Resource whose RID is exactly `rid`; its class then proves 2D (Texture2D, and neither
// layered, 3D nor a CanvasTexture wrapper). No node, no property, another RID or another class
// proves nothing. One lookup per unproven RID: the guard refuses (or adopts) it right after.
bool node_texture_proves_2d(std::uint64_t rid) {
  const std::vector<std::uint64_t> items = take_draw_items(rid);
  if (items.empty()) return false;
  static GDExtensionMethodBindPtr get = method_bind("Object", "get", 2760726917LL);
  static void *resource = Tags::tag("Resource");
  static void *texture_2d = Tags::tag("Texture2D");
  static void *layered = Tags::tag("TextureLayered");
  static void *texture_3d = Tags::tag("Texture3D");
  static void *canvas = Tags::tag("CanvasTexture");
  if (get == nullptr || resource == nullptr || texture_2d == nullptr) return false;
  for (const std::uint64_t item : items) {
    void *node = node_of(item);
    if (node == nullptr) continue;
    StringName key("texture");
    const GDExtensionConstTypePtr args[1] = {key.ptr()};
    VariantSlot value;
    g_iface.object_method_bind_ptrcall(get, node, args, value.data);
    if (value.type() != GDEXTENSION_VARIANT_TYPE_OBJECT) continue;
    void *object = nullptr;
    g_iface.get_variant_to_type_constructor(GDEXTENSION_VARIANT_TYPE_OBJECT)(&object, value.data);
    if (object == nullptr || as(object, resource) == nullptr ||
        get_rid(kResourceGetRid, object) != rid) continue;
    if (as(object, texture_2d) != nullptr && !as(object, layered) && !as(object, texture_3d) &&
        !as(object, canvas))
      return true;
  }
  return false;
}

void adopt_texture_locked_out(std::uint64_t rid) {
  ArmPhase phase(&AdoptMaterialStats::arm_texture_other_ns);
  if (g_arm_profile) ++g_arm_profile->arm_texture_other;
  const std::uint64_t t0 = arm_or_now_ns();
  const bool main = std::this_thread::get_id() == g_res_main;
  rs::RegistryKind kind = rs::RegistryKind::Texture2d;
  bool updated = true;
  const bool registered_now = rs::registry_on() && rs::registry_lookup(rid, &kind, &updated);
  const bool pristine = registered_now &&
                        rs::registry_family(kind) == rs::RegistryFamily::Texture && !updated;
  std::optional<WarmEntry> warm;
  {
    std::lock_guard<std::mutex> lock(g_res_mutex);
    const auto it = g_warm.find(rid);
    if (it != g_warm.end()) {
      warm.emplace(std::move(it->second));
      g_warm.erase(it);
    }
  }
  if (warm) {
    RegistryHoldRef hold;
    const bool stale_hold = warm->source == WarmSource::Hold &&
        (!registry_hold(rid, &hold) || hold.rec.seq != warm->hold_seq);
    if (stale_hold || warm_stale(warm->updated_at_warm, registered_now, updated)) {
      {
        std::lock_guard<std::mutex> lock(g_res_mutex);
        ++g_warm_stats.discarded_stale;
        if (warm->source == WarmSource::Reload) ++g_reload_stats.dropped_stale;
      }
      if (warm->body.task && warm->body.task->claim.cancel()) {
        warm->body.task->drop_source();
        warm_counters().note_cancel(warm_now_ns());
      }
      warm.reset();  // Image references are released outside the capture lock.
    } else {
      const bool promoted = hooks_warm_promote(warm->body.task);
      const bool in_flight = warm->body.job && !warm->body.job->done();
      const auto content = rs2::AdoptedContent::Current;
      bool decoded = false;
      const bool adopted = !mirror_instance().knows_texture(rid) &&
          hooks_adopt_texture_warm(rid, std::move(warm->body), declared(content),
                                   warm_source_name(warm->source), &decoded);
      std::lock_guard<std::mutex> lock(g_res_mutex);
      if (promoted) ++g_warm_stats.promoted;
      if (adopted) {
        ++g_res_stats.textures;
        if (declared(content) == rs2::AdoptedContent::Current) ++g_res_stats.textures_current;
        else ++g_res_stats.textures_creation;
        if (warm->source == WarmSource::Cache) ++g_res_stats.compressed;
        if (warm->source == WarmSource::Registry) ++g_res_stats.textures_registry;
        if (warm->source == WarmSource::Hold) ++g_warm_stats.served_hold;
        if (decoded) ++g_res_stats.decoded;
        if (warm->source == WarmSource::Reload) {
          ++g_res_stats.textures_reload;
          ++g_reload_stats.adopted_from_reload;
          for (auto &entry : g_reload_entries) {
            if (entry.rid == rid && !entry.code) { entry.adopted = true; break; }
          }
          ++g_warm_stats.served_reload;
        }
        ++g_warm_stats.served;
        if (in_flight) ++g_warm_stats.served_in_flight;
        if (g_arm_profile) {
          --g_arm_profile->arm_texture_other;
          ++g_arm_profile->arm_texture_warm;
          // Charge the entire lookup/promotion/publication to the warm phase.
          g_arm_phase = &AdoptMaterialStats::arm_texture_warm_ns;
          if (in_flight) {
            ++g_arm_profile->arm_texture_in_flight;
            g_arm_profile->arm_texture_in_flight_ns += arm_or_now_ns() - t0;
          }
        }
      } else {
        ++g_warm_stats.discarded_superseded;
        if (warm->source == WarmSource::Reload) ++g_reload_stats.dropped_unreferenced;
      }
      g_res_stats.lookup_ns += arm_or_now_ns() - t0;
      return;
    }
  }
  // Warm hits retain their eager arm-time preparation and promotion. Only misses wait
  // for the attached frame callback, including the main-thread Image duplication.
  if (rid != g_stage_current && stage_queue(rid)) {
    if (g_arm_profile) {
      --g_arm_profile->arm_texture_other;
      ++g_arm_profile->arm_texture_queued;
      g_arm_phase = &AdoptMaterialStats::arm_texture_queued_ns;
    }
    return;
  }
  RegistryHoldRef hold;
  const bool held = registered_now && registry_hold(rid, &hold);
  {
    std::unique_lock<std::mutex> lock(g_res_mutex);
    if (main && !pristine && !held && !g_census.built) {
      if (g_census_wanted.load(std::memory_order_relaxed)) {
        // The current staged item stays pending while attach's census is unfinished.
        lock.unlock();
        if (!stage_queue(rid)) queue_offmain(rid, RefKind::Texture);
        return;
      }
      build_census();
    }
  }
  std::unique_ptr<RefSlot> reload_source;
  {
    std::lock_guard<std::mutex> lock(g_res_mutex);
    auto it = g_reload_sources.find(rid);
    if (it != g_reload_sources.end()) {
      reload_source = std::move(it->second);
      g_reload_sources.erase(it);
    }
  }
  RefSlot creation;
  bool compressed = false;
  const bool gl_readback = !held && !reload_source && gl_texture_readback();
  bool canvas_wrapper = false;
  if (!held && !reload_source) {
    if (gl_readback) {
      TextureProof proof = TextureProof::Unknown;
      {
        std::lock_guard<std::mutex> lock(g_res_mutex);
        if (!pristine) compressed = census_compressed_at_reference(rid);
        const auto it = g_texture_proofs.find(rid);
        if (it != g_texture_proofs.end()) proof = it->second;
        canvas_wrapper = g_canvas_resource_rids.count(rid) || g_census.canvas_textures.count(rid);
      }
      const bool kind_proves_2d = registered_now &&
          (kind == RegistryKind::Texture2d || kind == RegistryKind::TexturePlaceholder) &&
          !rs::registry_texture_storage_unproven(rid);
      bool proven = proof != TextureProof::Disproven &&
          (proof == TextureProof::Proven || compressed || kind_proves_2d);
      if (!proven && !canvas_wrapper && main && proof == TextureProof::Unknown &&
          node_texture_proves_2d(rid)) {
        remember_texture_proof(rid, TextureProof::Proven);
        std::lock_guard<std::mutex> lock(g_res_mutex);
        ++g_res_stats.node_proven;
        proven = true;
      }
      if (proven || canvas_wrapper) take_draw_items(rid);
      if (!proven && !canvas_wrapper) {
        auto record = refusal_record(rid, "not-2d-unproven");
        std::lock_guard<std::mutex> lock(g_res_mutex);
        if (refuse_locked(rid, Refusal::Texture)) {
          ++g_res_stats.textures_refused;
          ++g_res_stats.refused_not_2d_unproven;
          record_refusal_locked(std::move(record));
        }
        g_res_stats.lookup_ns += arm_or_now_ns() - t0;
        return;
      }
    }
    void *rs_singleton = singleton_object("RenderingServer");
    if (rs_singleton != nullptr && !canvas_wrapper) {
      const GDExtensionConstTypePtr args[1] = {&rid};
      // RenderingDevice::texture_get_data_async requires the render thread (Godot 4.5
      // ERR_RENDER_THREAD_GUARD). This attached callback runs on the main thread and
      // capture has no calibrated render-thread submission/callback lifetime path.
      // Keep the synchronous getter here, inside the per-frame adoption budget.
#ifdef GRC_GL_READBACK_PROBE
      // Probe builds intercept the hazardous RID before entering the engine getter.
      const char *probe_rid = rs::env("GRC_TEST_NON2D_RID");
      if (probe_rid && std::strtoull(probe_rid, nullptr, 10) == rid) {
        const char *allow_rd = rs::env("GRC_TEST_ALLOW_RD_READBACK");
        const bool skip = !allow_rd || std::strcmp(allow_rd, "1") != 0;
        std::fprintf(stderr, "GRC_GL_READBACK_PROBE attempted rid=%llu layers=3 skipped=%d\n",
                     static_cast<unsigned long long>(rid), skip ? 1 : 0);
        if (!skip) ptrcall(kRsTexture2dGet, rs_singleton, args, &creation.slot);
      } else
#endif
      ptrcall(kRsTexture2dGet, rs_singleton, args, &creation.slot);
    }
  }
  void *creation_image = held ? const_cast<void *>(hold.image.get()) :
      reload_source ? reload_source->object() : creation.object();
  if (creation_image == nullptr) {
    // A pre-load CanvasTexture has no image getter. Try the cached Resource census, then the
    // opt-in exact-build storage resolver. Unvalidated layouts, placeholders and unresolved
    // channel bindings retain the existing no-image refusal.
    auto record = refusal_record(rid, "no-image");
    const bool adopted_canvas = main &&
        (adopt_canvas_texture_locked_out(rid) || adopt_canvas_texture_resolved(rid));
    if (stage_pending(rid)) return;
    std::lock_guard<std::mutex> lock(g_res_mutex);
    if (adopted_canvas) {
      ++g_res_stats.textures;
      ++g_res_stats.textures_canvas;
      ++g_res_stats.canvas_residual;
    } else if (refuse_locked(rid, Refusal::Texture)) {
      ++g_res_stats.textures_refused;
      ++g_res_stats.refused_no_image;
      record_refusal_locked(std::move(record));
    }
    g_res_stats.lookup_ns += arm_or_now_ns() - t0;
    return;
  }
  if (!held && !reload_source && g_stage_current == rid) {
    const auto shape = shape_of(creation_image);
    auto bytes = expected_data_bytes(shape.format, shape.width, shape.height, shape.mipmaps);
    if (bytes < 0) bytes = vram_data_bytes(shape.format, shape.width, shape.height, shape.mipmaps);
    std::lock_guard<std::mutex> lock(g_stage_mutex);
    if (bytes > 0) g_stage_stats.readback_bytes += bytes;
  }
  if (!held && !reload_source && fault() != AdoptFault::ReloadOff) {
    RegistryTextureRecord record;
    const bool registered = registry_texture(rid, &record);
    const Shape shape = reload_shape(shape_of(creation_image));
    const bool evicted = registered && record.facts.known && evicted_signature(shape, record.facts);
    const bool unverifiable = g_res_dummy_host.load(std::memory_order_relaxed) &&
                              !registry_lookup(rid, nullptr) && shape.width == 1 &&
                              shape.height == 1 && shape.format == 0 && !shape.mipmaps;
    if (evicted || unverifiable) {
      ReloadEntry entry;
      entry.rid = rid;
      entry.cause = evicted ? ReloadCause::Evicted : ReloadCause::Residual;
      entry.record = {record.facts.width, record.facts.height, record.facts.format, record.facts.mipmaps};
      entry.loaded = shape;
      reload_refuse(std::move(entry), evicted ? ReloadRefusal::EvictedMidArm :
                                             ReloadRefusal::EvictedUnverifiable);
      return;
    }
  }
  if (!held && !reload_source && !pristine && !gl_readback) {
    std::lock_guard<std::mutex> lock(g_res_mutex);
    compressed = census_compressed_at_reference(rid);
  }
  void *image = creation_image;
  rs2::AdoptedContent content = rs2::AdoptedContent::Creation;
  const char *source = "dummy";
  bool atlas = false;
  RefSlot current;
  if (held) {
    content = rs2::AdoptedContent::Current;
    source = "hold";
  } else if (reload_source) {
    content = rs2::AdoptedContent::Current;
    source = "reload";
  } else if (pristine) {
    content = rs2::AdoptedContent::Current;  // LAR6: never updated, so the creation copy is current
    source = "registry";
  } else if (compressed) {
    content = rs2::AdoptedContent::Current;  // never updated in place (D6, render-stream-8.md)
    source = "cache";
  } else if (main) {
    RefSlot ts_holder;
    void *ts = text_server(&ts_holder);
    if (ts != nullptr && find_atlas_page(ts, rid, shape_of(creation_image), &current)) {
      atlas = true;
      content = rs2::AdoptedContent::Current;
      if (fault() == AdoptFault::AtlasFromDummy) {
        source = "dummy";  // the fault: the stale copy, still declared current
      } else {
        image = current.object();
        source = "textserver";
      }
    }
  }
  bool decoded = false;
  bool adopted = false;
  // The page test may have flushed a dirty page through the hooked update, which adopted it.
  if (!mirror_instance().knows_texture(rid)) {
    adopted = hooks_adopt_texture(rid, image, declared(content), source, &decoded);
  }
  std::lock_guard<std::mutex> lock(g_res_mutex);
  if (adopted) {
    if (warm_eligible_at_reference(reload_source != nullptr, pristine, compressed,
        g_warm_census_at_warm && (registered_now || g_census.built_this_arm), held)) {
      ++g_warm_stats.decode_at_reference;
      if (g_warm_stats.decode_at_reference_rids.size() < 32)
        g_warm_stats.decode_at_reference_rids.push_back(rid);
    } else if (registered_now) ++g_warm_stats.lazy_at_reference.updated;
    else ++g_warm_stats.lazy_at_reference.unregistered;
    ++g_res_stats.textures;
    if (declared(content) == rs2::AdoptedContent::Current) {
      ++g_res_stats.textures_current;
    } else {
      ++g_res_stats.textures_creation;
    }
    if (atlas) ++g_res_stats.atlas_pages;
    if (compressed) ++g_res_stats.compressed;
    if (reload_source) {
      ++g_res_stats.textures_reload;
      ++g_reload_stats.adopted_from_reload;
      for (auto &entry : g_reload_entries) {
        if (entry.rid == rid && !entry.code) { entry.adopted = true; break; }
      }
    } else if (pristine) ++g_res_stats.textures_registry;
    if (held) ++g_warm_stats.lazy_from_hold;
    if (decoded) ++g_res_stats.decoded;
  } else if (reload_source) {
    ++g_reload_stats.dropped_unreferenced;
  }
  g_res_stats.lookup_ns += arm_or_now_ns() - t0;
}

// LAR1 (design R4; M9 folded in): the texture family's dispatch (materialize's RefKind::Texture,
// every CanvasTexture's channels). A RID the mirror already knows, or one this stream refused, is
// never read back again; otherwise it dispatches on the kind the registry recorded -- a
// CanvasTexture from its recorded channels, anything else through the texture read-back. Main
// thread (materialize queues an off-main reference).
void materialize_texture(std::uint64_t rid, TextureProof proof);

// VS2 (Q3b(4)): a registered TextureProxy is never read back (texture_2d_get on a proxy returns its
// target's image, or nothing on the dummy); it is adopted by resolution, as texture_proxy_create
// resolves it: the recorded (adjacency) viewport, else the base (adopted first when it is a plain
// texture), else unresolved for the node route. The registry records the kind only when viewports
// are live, so this never runs otherwise.
void adopt_proxy_registered(std::uint64_t rid, const rs::RegistryProxy &proxy, TextureProof proof) {
  const std::uint64_t t0 = now_ns();
  const std::uint64_t frame = hooks_current_frame();
  std::uint64_t rt_viewport = 0;
  if (proxy.viewport != 0) {
    hooks_adopt_proxy(rid, 0, proxy.viewport, frame);
  } else if (proxy.base != 0 && render_target_viewport(proxy.base, &rt_viewport)) {
    // A rendered host's scene ViewportTexture re-pointed to a render target (D7 "by base RID"):
    // bound to that viewport, never read back.
    hooks_adopt_proxy(rid, 0, rt_viewport, frame);
  } else if (proxy.base != 0) {
    // A base naming a render target (rendered host) or another proxy is resolved by the mirror
    // (rt -> its viewport; proxy-of-proxy -> unresolved); only a plain texture is adopted first.
    rs::RegistryProxy nested;
    rs::RegistryKind base_kind = rs::RegistryKind::Texture2d;
    if (rs::registry_lookup(proxy.base, &base_kind) &&
        base_kind == rs::RegistryKind::TexturePlaceholder) {
      // A placeholder has no image to read back (texture_2d_get refuses it `no-image`): adopted as
      // what it is. AnimatedTexture's proxy names one on every headless host (its re-point runs
      // only in frame_pre_draw, which the dummy never emits).
      hooks_adopt_placeholder(proxy.base, frame);
    } else if (!rs::registry_is_viewport(proxy.base) && !rs::registry_proxy(proxy.base, &nested)) {
      materialize_texture(proxy.base, proof);
    }
    if (stage_pending(proxy.base)) {
      stage_queue(rid);
      return;
    }
    hooks_adopt_proxy(rid, proxy.base, 0, frame);
  } else {
    hooks_adopt_proxy(rid, 0, 0, frame);
  }
  std::lock_guard<std::mutex> lock(g_res_mutex);
  ++g_res_stats.proxies;
  if (proxy.viewport != 0) ++g_res_stats.proxies_viewport;
  else if (rt_viewport != 0) ++g_res_stats.proxies_render_target;
  else if (proxy.base != 0) ++g_res_stats.proxies_base;
  else ++g_res_stats.proxies_unbased;
  g_res_stats.lookup_ns += now_ns() - t0;
}

// VS2 (Q3b(4)): a viewport's render-target texture drawn directly (a RegistryKind::Viewport RID
// the mirror does not map) is never read back: refused, typed `viewport`, once per stream.
void refuse_viewport_texture(std::uint64_t rid) {
  auto record = refusal_record(rid, "viewport");
  std::lock_guard<std::mutex> lock(g_res_mutex);
  if (refuse_locked(rid, Refusal::Texture)) {
    ++g_res_stats.textures_refused;
    ++g_res_stats.refused_viewport;
    record_refusal_locked(std::move(record));
  }
}

void materialize_texture(std::uint64_t rid, TextureProof proof) {
  if (rid == 0 || mirror_instance().knows_texture(rid) || is_refused(rid)) {
    return;
  }
  if (gl_texture_readback()) remember_texture_proof(rid, proof);
  if (rs::registry_on()) {
    rs::RegistryProxy proxy;
    if (rs::registry_proxy(rid, &proxy)) {
      if (proof == TextureProof::Unknown && gl_texture_readback()) {
        std::lock_guard<std::mutex> lock(g_res_mutex);
        const auto it = g_texture_proofs.find(rid);
        if (it != g_texture_proofs.end()) proof = it->second;
      }
      adopt_proxy_registered(rid, proxy, proof);
      return;
    }
    // A viewport RID, or a rendered host's render-target texture (texture_2d_get on it would read
    // the render target back, D7): never read back.
    if (rs::registry_is_viewport(rid) || render_target_viewport(rid, nullptr)) {
      refuse_viewport_texture(rid);
      return;
    }
  }
  rs::RegistryCanvasTexture canvas;
  if (rs::registry_on() && rs::registry_canvas_texture(rid, &canvas)) {
    adopt_canvas_texture_registered(rid, canvas);
    return;
  }
  adopt_texture_locked_out(rid);
}

// mesh_get_surface's Dictionary value under `key`, into `out` (a Variant slot).
void dict_get(void *dict, const char *key, VariantSlot *out) {
  static GDExtensionPtrBuiltInMethod get = nullptr;
  if (get == nullptr) {
    StringName name("get");
    get = g_iface.variant_get_ptr_builtin_method(GDEXTENSION_VARIANT_TYPE_DICTIONARY, name.ptr(),
                                                  2205440559LL);
  }
  if (get == nullptr) {
    return;
  }
  OwnedString key_string(key);
  VariantSlot key_variant;
  g_iface.get_variant_from_type_constructor(GDEXTENSION_VARIANT_TYPE_STRING)(key_variant.data,
                                                                             key_string.data);
  VariantSlot fallback;
  const GDExtensionConstTypePtr args[2] = {key_variant.data, fallback.data};
  get(dict, args, out->data, 2);
}

template <typename T>
bool variant_as(VariantSlot *v, GDExtensionVariantType type, T *out) {
  if (v->type() != type) {
    return false;
  }
  g_iface.get_variant_to_type_constructor(type)(out, v->data);
  return true;
}

// A PackedByteArray value copied out of the Dictionary (owned bytes).
std::vector<std::uint8_t> dict_bytes(void *dict, const char *key) {
  std::vector<std::uint8_t> out;
  VariantSlot v;
  dict_get(dict, key, &v);
  if (v.type() != GDEXTENSION_VARIANT_TYPE_PACKED_BYTE_ARRAY) {
    return out;
  }
  Builtin bytes(GDEXTENSION_VARIANT_TYPE_PACKED_BYTE_ARRAY);
  g_iface.get_variant_to_type_constructor(GDEXTENSION_VARIANT_TYPE_PACKED_BYTE_ARRAY)(bytes.ptr(),
                                                                                    v.data);
  const std::uint8_t *cow = nullptr;
  std::memcpy(&cow, bytes.data + 8, sizeof(cow));
  const std::int64_t count = cowdata_size(cow);
  if (cow != nullptr && count > 0) {
    out.assign(cow, cow + count);
  }
  return out;
}

std::int64_t dict_int(void *dict, const char *key) {
  VariantSlot v;
  dict_get(dict, key, &v);
  std::int64_t out = 0;
  variant_as(&v, GDEXTENSION_VARIANT_TYPE_INT, &out);
  return out;
}

void adopt_mesh_locked_out(std::uint64_t rid) {
  const std::uint64_t t0 = now_ns();
  void *rs_singleton = singleton_object("RenderingServer");
  if (rs_singleton == nullptr) {
    return;
  }
  const GDExtensionConstTypePtr a1[1] = {&rid};
  std::int64_t count = 0;
  ptrcall(kRsMeshGetSurfaceCount, rs_singleton, a1, &count);
  struct Owned {
    std::vector<std::uint8_t> vertex, attribute, skin, index;
  };
  std::vector<Owned> owned(static_cast<std::size_t>(count > 0 ? count : 0));
  std::vector<AdoptSurface> surfaces;
  for (std::int64_t i = 0; i < count; ++i) {
    Builtin dict(GDEXTENSION_VARIANT_TYPE_DICTIONARY);
    const GDExtensionConstTypePtr a2[2] = {&rid, &i};
    ptrcall(kRsMeshGetSurface, rs_singleton, a2, dict.ptr());
    Owned &o = owned[static_cast<std::size_t>(i)];
    AdoptSurface a;
    a.primitive = static_cast<std::int32_t>(dict_int(dict.ptr(), "primitive"));
    a.format = static_cast<std::uint64_t>(dict_int(dict.ptr(), "format"));
    a.vertex_count = static_cast<std::uint32_t>(dict_int(dict.ptr(), "vertex_count"));
    a.index_count = static_cast<std::uint32_t>(dict_int(dict.ptr(), "index_count"));
    o.vertex = dict_bytes(dict.ptr(), "vertex_data");
    o.attribute = dict_bytes(dict.ptr(), "attribute_data");
    o.skin = dict_bytes(dict.ptr(), "skin_data");
    o.index = dict_bytes(dict.ptr(), "index_data");
    {
      VariantSlot v;
      dict_get(dict.ptr(), "aabb", &v);
      variant_as(&v, GDEXTENSION_VARIANT_TYPE_AABB, &a.aabb);
    }
    {
      VariantSlot v;
      dict_get(dict.ptr(), "uv_scale", &v);
      variant_as(&v, GDEXTENSION_VARIANT_TYPE_VECTOR4, &a.uv_scale);
    }
    {
      VariantSlot v;
      dict_get(dict.ptr(), "blend_shapes", &v);
      a.blend_shape_bytes = v.type() != GDEXTENSION_VARIANT_TYPE_NIL ? 1 : 0;
    }
    a.vertex = o.vertex.data();
    a.vertex_bytes = o.vertex.size();
    a.attribute = o.attribute.data();
    a.attribute_bytes = o.attribute.size();
    a.skin = o.skin.data();
    a.skin_bytes = o.skin.size();
    a.index = o.index.data();
    a.index_bytes = o.index.size();
    surfaces.push_back(a);
  }
  float aabb[6] = {};
  ptrcall(kRsMeshGetCustomAabb, rs_singleton, a1, aabb);
  const bool adopted = hooks_adopt_mesh(rid, surfaces, aabb);
  std::lock_guard<std::mutex> lock(g_res_mutex);
  if (adopted) {
    ++g_res_stats.meshes;
    g_res_stats.mesh_surfaces += static_cast<std::uint32_t>(surfaces.size());
  } else if (refuse_locked(rid, Refusal::Mesh)) {
    ++g_res_stats.meshes_refused;  // never read back again this stream
  }
  g_res_stats.lookup_ns += now_ns() - t0;
}

}  // namespace

bool parse_adopt_fault(const char *value, bool adopt, AdoptFault *out, std::string *error) {
  *out = AdoptFault::None;
  const std::string text = value != nullptr ? value : "";
  if (text.empty()) {
    return true;
  }
  if (text == "hold-off-skip-republish") {
    *out = AdoptFault::HoldOffSkipRepublish;
  } else if (text == "hold-off") {
    *out = AdoptFault::HoldOff;
  } else if (text == "warm-off") {
    *out = AdoptFault::WarmOff;
  } else if (text == "no-resources") {
    *out = AdoptFault::NoResources;
  } else if (text == "atlas-from-dummy") {
    *out = AdoptFault::AtlasFromDummy;
  } else if (text == "claim-current") {
    *out = AdoptFault::ClaimCurrent;
  } else if (text == "no-include-path") {
    *out = AdoptFault::NoIncludePath;
  } else if (text == "no-particles") {
    *out = AdoptFault::NoParticles;
  } else if (text == "registry-off") {
    *out = AdoptFault::RegistryOff;
  } else if (text == "registry-mm-stride") {
    *out = AdoptFault::RegistryMmStride;
  } else if (text == "registry-keep-freed") {
    *out = AdoptFault::RegistryKeepFreed;
  } else if (text == "registry-skip-params") {
    *out = AdoptFault::RegistrySkipParams;
  } else if (text == "registry-drop-binding") {
    *out = AdoptFault::RegistryDropBinding;
  } else if (text == "registry-skip-particles") {
    *out = AdoptFault::RegistrySkipParticles;
  } else if (text == "reload-off") {
    *out = AdoptFault::ReloadOff;
  } else if (text == "reload-skip-verify") {
    *out = AdoptFault::ReloadSkipVerify;
  } else if (text == "skip-htr-restore") {
    *out = AdoptFault::SkipHtrRestore;
  } else if (text == "registry-queue-drop") {
    *out = AdoptFault::RegistryQueueDrop;
  } else {
    *error = "invalid GRC_ADOPT_FAULT=" + text +
             " (expected no-resources, atlas-from-dummy, claim-current, no-include-path, "
             "no-particles, registry-off, registry-keep-freed, registry-mm-stride, "
             "registry-skip-params, registry-drop-binding, registry-skip-particles, "
             "registry-queue-drop, reload-off, reload-skip-verify, skip-htr-restore, warm-off, hold-off or hold-off-skip-republish)";
    return false;
  }
  if (!adopt) {
    *error = "GRC_ADOPT_FAULT=" + text + " acts on lazy adoption; set GRC_ADOPT=arm";
    return false;
  }
  return true;
}

const char *adopt_fault_name(AdoptFault f) {
  switch (f) {
  case AdoptFault::HoldOffSkipRepublish: return "hold-off-skip-republish";
  case AdoptFault::HoldOff: return "hold-off";
  case AdoptFault::WarmOff: return "warm-off";
  case AdoptFault::ReloadOff: return "reload-off";
  case AdoptFault::ReloadSkipVerify: return "reload-skip-verify";
  case AdoptFault::SkipHtrRestore: return "skip-htr-restore";
  case AdoptFault::None: return "none";
  case AdoptFault::NoResources: return "no-resources";
  case AdoptFault::AtlasFromDummy: return "atlas-from-dummy";
  case AdoptFault::ClaimCurrent: return "claim-current";
  case AdoptFault::NoIncludePath: return "no-include-path";
  case AdoptFault::NoParticles: return "no-particles";
  case AdoptFault::RegistryOff: return "registry-off";
  case AdoptFault::RegistryKeepFreed: return "registry-keep-freed";
  case AdoptFault::RegistryMmStride: return "registry-mm-stride";
  case AdoptFault::RegistrySkipParams: return "registry-skip-params";
  case AdoptFault::RegistryDropBinding: return "registry-drop-binding";
  case AdoptFault::RegistrySkipParticles: return "registry-skip-particles";
  case AdoptFault::RegistryQueueDrop: return "registry-queue-drop";
  }
  return "none";
}

bool holds_dropped_by_fault() {
  return fault() == AdoptFault::HoldOff || fault() == AdoptFault::HoldOffSkipRepublish;
}

void adopt_emitters_reset();                  // PM7, below
void adopt_emitters_forget(std::uint64_t rid);  // PM7, below

void adopt_resources_begin(AdoptFault f, bool dummy_host) {
#ifndef GRC_ADOPT_TEST
  if (!dummy_host) canvas_texture_readback_requires_2d();  // Main thread, before reference admission.
#endif
  stage_end();
  adopt_emitters_reset();
  queue_reset();
  RidMap<std::unique_ptr<RefSlot>> dropped;
  RidMap<WarmEntry> dropped_warm;
  std::lock_guard<std::mutex> lock(g_res_mutex);
  std::swap(dropped_warm, g_warm);
  warm_reset_locked();
  warm_counters().reset();
  g_warm_stats.fault = adopt_fault_name(f);
  std::swap(dropped, g_reload_sources);
  g_texture_proofs.clear();
  g_canvas_resource_rids.clear();
  g_texture_draw_items.clear();
  g_res_stats = AdoptResourceStats();
  g_reload_stats = ReloadStats();
  g_reload_stats.fault = adopt_fault_name(f);
  g_reload_entries.clear();
  g_reload_entries_dropped = 0;
  g_refusal_records.clear();
  g_refusal_records.reserve(kRefusalRecordCap);
  g_refusal_records_dropped = 0;
  g_refusal_counts = RefusalCounts();
  g_refused_textures.store(0, std::memory_order_release);
  g_refused.clear();  // LAR6: every family's refusals, PM7's emitters and process materials too
  g_census.fonts_validated = false;
  g_census.built_this_arm = false;
  g_res_main = std::this_thread::get_id();
  g_res_fault.store(static_cast<int>(f), std::memory_order_release);
  g_res_dummy_host.store(dummy_host, std::memory_order_relaxed);
  g_res_active.store(true, std::memory_order_seq_cst);
}

WarmStats adopt_warm_at_arm(std::uint64_t arm_t0_ns, const std::string &workers) {
  const auto t0 = warm_now_ns();
  WarmStats stats;
  stats.fault = adopt_fault_name(fault());
  stats.workers = workers;
  if (holds_dropped_by_fault())
    stats.hold_dropped_fault = registry_holds_drop_all(HoldDrop::Fault);
  const auto holds = registry_hold_stats();
  stats.held_at_arm = holds.live.entries;
  stats.held_bytes_at_arm = holds.live.bytes;
  if (fault() == AdoptFault::WarmOff) stats.skipped = "fault-warm-off";
  else if (fault() == AdoptFault::NoResources) stats.skipped = "fault-no-resources";
  else if (fault() == AdoptFault::RegistryKeepFreed) stats.skipped = "fault-registry-keep-freed";
  else if (fault() == AdoptFault::RegistryOff || !registry_on()) stats.skipped = "no-registry";
  else if (!adopt_binds_ready(nullptr)) stats.skipped = "binds";
  if (!stats.skipped.empty()) {
    std::lock_guard<std::mutex> lock(g_res_mutex);
    g_warm_stats = stats;
    return stats;
  }
  void *server = singleton_object("RenderingServer");
  std::vector<RegistryTextureRecord> records;
  registry_textures(&records);
  std::unordered_map<std::uint64_t, std::string> compressed;
  bool warm_census = false;
  {
    std::lock_guard<std::mutex> lock(g_res_mutex);
    g_warm_census_at_warm = g_census.built;
    stats.census_at_warm = g_census.built;
    if (g_census.built) compressed = g_census.compressed;
    warm_census = g_census.built_this_arm;
  }
  const auto prepare = [&](WarmSource source, void *image, WarmBody *body) {
    hooks_warm_texture(image, body);
    if (body->job) ++stats.jobs;
    else ++stats.sync_coded;
    if (body->copy.status != "ok") ++stats.not_ok;
    ++stats.queued;
    if (source == WarmSource::Reload) {
      ++stats.from_reload;
      stats.from_reload_bytes += std::max<std::int64_t>(body->source_data_bytes, 0);
    } else if (source == WarmSource::Hold) ++stats.from_hold;
    else if (source == WarmSource::Registry) ++stats.from_registry;
    else ++stats.from_cache;
  };
  for (const auto &rec : records) {
    WarmClassInput input;
    input.registered = true;
    input.texture2d = rec.kind == RegistryKind::Texture2d;
    input.updated = rec.updated;
    input.held = rec.held;
    input.released = rec.released;
    input.census_built = stats.census_at_warm;
    input.census_compressed = compressed.count(rec.rid) != 0;
    input.mirror_known = mirror_instance().knows_texture(rec.rid);
    input.refused = is_refused(rec.rid);
    {
      std::lock_guard<std::mutex> lock(g_res_mutex);
      input.has_reload_source = g_reload_sources.count(rec.rid) != 0;
    }
    input.reload_off = fault() == AdoptFault::ReloadOff;
    if (input.texture2d) ++stats.scanned.registered_2d;
    WarmSource source;
    switch (warm_class(input, &source)) {
      case WarmSkip::MirrorKnown: ++stats.scanned.mirror_known; continue;
      case WarmSkip::Refused: ++stats.scanned.refused; continue;
      case WarmSkip::NotTexture2d: ++stats.skipped_by.not_texture2d; continue;
      case WarmSkip::Released: ++stats.skipped_by.released; continue;
      case WarmSkip::Updated: ++stats.skipped_by.updated; continue;
      case WarmSkip::None: break;
    }
    WarmBody body;
    RegistryHoldRef hold;
    {
      RefSlot image;
      std::unique_ptr<RefSlot> reload_source;
      if (source == WarmSource::Hold) {
        if (!registry_hold(rec.rid, &hold)) { ++stats.skipped_by.no_image; continue; }
      } else if (source == WarmSource::Reload) {
        std::lock_guard<std::mutex> lock(g_res_mutex);
        const auto it = g_reload_sources.find(rec.rid);
        if (it != g_reload_sources.end()) {
          reload_source = std::move(it->second);
          g_reload_sources.erase(it);
        }
      } else if (source == WarmSource::Registry && gl_texture_readback() &&
                 registry_texture_storage_unproven(rec.rid)) {
        // The record's storage was replaced from an unregistered source; the getter would size a
        // one-layer buffer for it. The lazy reference refuses it as not-2d-unproven.
        ++stats.skipped_by.unproven;
        continue;
      } else if (server) {
        const GDExtensionConstTypePtr args[1] = {&rec.rid};
        ptrcall(kRsTexture2dGet, server, args, &image.slot);
      }
      void *object = source == WarmSource::Hold ? const_cast<void *>(hold.image.get()) :
          reload_source ? reload_source->object() : image.object();
      if (!object) { ++stats.skipped_by.no_image; continue; }
      if (source != WarmSource::Hold && source != WarmSource::Reload && !input.reload_off && rec.facts.known &&
          evicted_signature(reload_shape(shape_of(object)), rec.facts)) {
        ++stats.skipped_by.evicted;
        continue;
      }
      prepare(source, object, &body);
    }
    {
      std::lock_guard<std::mutex> lock(g_res_mutex);
      g_warm[rec.rid] = {source, rec.updated, std::move(body), hold.rec.seq};
    }
  }
  // Cached textures can predate the registry. Only a census built or refreshed this arm
  // queues unregistered textures; rendered re-arms retain it for lookups alone.
  void *loader = singleton_object("ResourceLoader");
  StringName ctex_name("CompressedTexture2D");
  void *ctex_tag = g_iface.classdb_get_class_tag(ctex_name.ptr());
  for (const auto &cached : compressed) {
    if (!warm_census || !loader || !ctex_tag) break;
    const auto rid = cached.first;
    if (registry_lookup(rid, nullptr) || mirror_instance().knows_texture(rid) || is_refused(rid)) continue;
    {
      std::lock_guard<std::mutex> lock(g_res_mutex);
      if (g_reload_sources.count(rid) || g_warm.count(rid)) continue;
    }
    ++stats.scanned.census_unregistered;
    OwnedString path(cached.second);
    const GDExtensionConstTypePtr cached_args[] = {path.data};
    RefSlot res;
    ptrcall(kLoaderGetCachedRef, loader, cached_args, &res.slot);
    void *obj = res.object();
    if (!obj || !g_iface.object_cast_to(obj, ctex_tag) || get_rid(kResourceGetRid, obj) != rid) {
      ++stats.skipped_by.no_image;
      continue;
    }
    WarmBody body;
    {
      RefSlot image;
      if (server) {
        const GDExtensionConstTypePtr args[] = {&rid};
        ptrcall(kRsTexture2dGet, server, args, &image.slot);
      }
      if (!image.object()) { ++stats.skipped_by.no_image; continue; }
      const Shape shape = reload_shape(shape_of(image.object()));
      if (shape.width == 1 && shape.height == 1 && shape.format == 0 && !shape.mipmaps) {
        ++stats.skipped_by.evicted;
        continue;
      }
      prepare(WarmSource::Cache, image.object(), &body);
    }
    std::lock_guard<std::mutex> lock(g_res_mutex);
    g_warm[rid] = {WarmSource::Cache, false, std::move(body)};
  }
  RidMap<std::unique_ptr<RefSlot>> residual;
  {
    std::lock_guard<std::mutex> lock(g_res_mutex);
    std::swap(residual, g_reload_sources);
  }
  std::vector<std::uint64_t> residual_rids;
  residual.for_each([&](const auto &entry) { residual_rids.push_back(entry.first); });
  for (const auto rid : residual_rids) {
    auto image = std::move(residual.find(rid)->second);
    residual.erase(rid);
    WarmBody body;
    prepare(WarmSource::Reload, image->object(), &body);
    image.reset();
    std::lock_guard<std::mutex> lock(g_res_mutex);
    g_warm[rid] = {WarmSource::Reload, false, std::move(body)};
  }
  const auto end = warm_now_ns();
  std::lock_guard<std::mutex> lock(g_res_mutex);
  stats.reload_sources_left = g_reload_sources.size();
  stats.reload_us = g_reload_stats.reload_us;
  stats.census_us = g_reload_stats.census_us;
  stats.warm_queue_us = (end - t0) / 1000;
  stats.arm_to_warm_queued_ms = (end - arm_t0_ns) / 1e6;
  // Frees can classify entries already inserted while the pass prepares its next body.
  stats.cancelled_freed = g_warm_stats.cancelled_freed;
  stats.discarded_freed = g_warm_stats.discarded_freed;
  stats.discarded_superseded = g_warm_stats.discarded_superseded;
  g_warm_stats = stats;
  g_warm_jobs = stats.jobs;
  g_warm_pass_end_ns = end;
  g_warm_arm_t0_ns = arm_t0_ns;
  g_warm_pass_done = true;
  if (g_warm_jobs == 0) {
    g_warm_stats.warm_complete = true;
    g_warm_stats.arm_to_warm_complete_ms = stats.arm_to_warm_queued_ms;
    g_warm_stats.warm_cache_bytes = warm_bytes_locked();
    g_warm_complete_noted = true;
  }
  warm_snapshot_locked();
  return g_warm_stats;
}

bool adopt_warm_poll() {
  if (!g_warm_pass_done || g_warm_complete_noted) return false;
  auto &c = warm_counters();
  if (c.done.load(std::memory_order_acquire) + c.cancelled.load(std::memory_order_acquire) != g_warm_jobs)
    return false;
  std::lock_guard<std::mutex> lock(g_res_mutex);
  g_warm_complete_noted = true;
  g_warm_stats.warm_complete = true;
  g_warm_stats.arm_to_warm_complete_ms =
      (std::max(c.last_finish_ns.load(std::memory_order_relaxed), g_warm_pass_end_ns) - g_warm_arm_t0_ns) / 1e6;
  g_warm_stats.warm_cache_bytes = warm_bytes_locked();
  return true;
}

void adopt_warm_hint_sources(std::unordered_set<std::uint64_t> *offered,
                             std::vector<WarmHint> *out) {
  std::lock_guard<std::mutex> lock(g_res_mutex);
  g_warm.for_each([&](const auto &entry) {
    if (offered->count(entry.first) != 0) return;
    const WarmBody &body = entry.second.body;
    WarmHint hint;
    hint.rid = entry.first;
    hint.copy = body.copy;
    if (body.job != nullptr) {
      if (!body.job->done() || body.job->mispredict()) return;
      body.job->fill(&hint.copy);
      hint.body = body.job->bytes();
    } else {
      hint.body = body.bytes;
    }
    offered->insert(entry.first);
    if (hint.copy.status != "ok" || hint.body == nullptr) return;
    out->push_back(std::move(hint));
  });
}

bool adopt_warm_alive(std::uint64_t rid) {
  RegistryKind kind = RegistryKind::Texture2d;
  bool updated = true;
  const bool registered = registry_on() && registry_lookup(rid, &kind, &updated);
  std::lock_guard<std::mutex> lock(g_res_mutex);
  const auto it = g_warm.find(rid);
  if (it == g_warm.end()) return false;
  return !warm_stale(it->second.updated_at_warm, registered, updated);
}

void adopt_warm_cancel() {
  std::vector<std::shared_ptr<WarmTaskBase>> cancelled;
  {
    std::lock_guard<std::mutex> lock(g_res_mutex);
    g_warm.for_each([&](const auto &entry) {
      const auto &task = entry.second.body.task;
      if (task && task->claim.cancel()) {
        ++g_warm_stats.cancelled_disarm;
        cancelled.push_back(task);
      }
    });
  }
  for (const auto &task : cancelled) task->drop_source();
}

WarmStats adopt_warm_finish() {
  RidMap<WarmEntry> dropped;
  WarmStats stats;
  {
    std::lock_guard<std::mutex> lock(g_res_mutex);
    if (!g_warm_stats.warm_complete) g_warm_stats.warm_cache_bytes = warm_bytes_locked();
    g_warm.for_each([&](const auto &entry) {
      if (mirror_instance().knows_texture(entry.first)) ++g_warm_stats.discarded_superseded;
      else ++g_warm_stats.dropped_unreferenced;
      if (entry.second.source == WarmSource::Reload) ++g_reload_stats.dropped_unreferenced;
    });
    std::swap(dropped, g_warm);
    g_warm_stats.textures = {g_res_stats.textures, g_res_stats.textures_current,
        g_res_stats.textures_creation, g_res_stats.textures_refused, g_res_stats.refused_no_image,
        g_refusal_counts.recovered};
    g_warm_stats.final = true;
    warm_snapshot_locked();
    stats = g_warm_stats;
  }
  return stats;
}

WarmStats adopt_warm_stats() {
  std::lock_guard<std::mutex> lock(g_res_mutex);
  warm_snapshot_locked();
  return g_warm_stats;
}
std::string adopt_warm_json(std::uint64_t arm_index, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(g_res_mutex);
  g_warm_stats.arm_index = arm_index;
  g_warm_stats.frame = frame;
  warm_snapshot_locked();
  return warm_json(g_warm_stats);
}
std::size_t adopt_warm_entries_held() {
  std::lock_guard<std::mutex> lock(g_res_mutex);
  return g_warm.size();
}
std::uint64_t adopt_warm_cache_bytes() {
  std::lock_guard<std::mutex> lock(g_res_mutex);
  return warm_bytes_locked();
}

ReloadStats adopt_reload_at_arm() {
  const auto t0 = now_ns();
  if (!g_res_dummy_host.load(std::memory_order_relaxed) || fault() == AdoptFault::ReloadOff) {
    std::lock_guard<std::mutex> lock(g_res_mutex);
    g_reload_stats.skipped = fault() == AdoptFault::ReloadOff ? "fault-reload-off" : "not-dummy-host";
    return g_reload_stats;
  }
  const bool binds = reload_binds_ready();
  void *server = adopt_binds_ready(nullptr) ? singleton_object("RenderingServer") : nullptr;
  auto creation_shape = [server](std::uint64_t rid) {
    RefSlot image;
    if (server) {
      const GDExtensionConstTypePtr args[] = {&rid};
      ptrcall(kRsTexture2dGet, server, args, &image.slot);
    }
    return reload_shape(shape_of(image.object()));
  };
  std::vector<RegistryTextureRecord> records;
  registry_textures(&records);
  for (const auto &rec : records) {
    if (rec.kind != RegistryKind::Texture2d ||
        (rec.facts.known ? !release_tier(rec.facts.format) : !rec.released) ||
        mirror_instance().knows_texture(rec.rid) || is_refused(rec.rid)) continue;
    ++g_reload_stats.scanned.registered_vram;
    ReloadEntry e;
    e.rid = rec.rid;
    e.record = {rec.facts.width, rec.facts.height, rec.facts.format, rec.facts.mipmaps};
    if (rec.released) {
      e.cause = ReloadCause::Released;
      ++g_reload_stats.candidates.released;
    } else {
      if (!server || !evicted_signature(creation_shape(rec.rid), rec.facts)) continue;
      e.cause = ReloadCause::Evicted;
      ++g_reload_stats.candidates.evicted;
    }
    if (rec.path) e.path = utf8_of(rec.path.get());
    if (!binds) reload_refuse(std::move(e), ReloadRefusal::Failed, "binds");
    else if (rec.edited) reload_refuse(std::move(e), ReloadRefusal::UnsafeEdited);
    else if (!reload_path_valid(e.path)) reload_refuse(std::move(e), ReloadRefusal::NoPath);
    else if (!rec.facts.known) reload_refuse(std::move(e), ReloadRefusal::Mismatch, "no-facts");
    else reload_one(std::move(e), rec.path.get(), true, true);
  }
  // The cache is bounded by the census. Re-fetch each resource rather than trusting an old RID.
  std::unordered_map<std::uint64_t, std::string> compressed;
  if (adopt_binds_ready(nullptr)) {
    std::lock_guard<std::mutex> lock(g_res_mutex);
    if (!g_census.built) build_census();
    else {
      revalidate_census_textures();
      // Dummy-host reload refreshes the retained census for this arm's eager warm.
      g_census.built_this_arm = true;
    }
    compressed = g_census.compressed;
    g_reload_stats.census_us = g_res_stats.census_ns / 1000;
  }
  void *loader = adopt_binds_ready(nullptr) ? singleton_object("ResourceLoader") : nullptr;
  StringName ctex_name("CompressedTexture2D");
  void *ctex_tag = g_iface.classdb_get_class_tag(ctex_name.ptr());
  const bool residual_binds = g_reload_bind[kReloadWidth] && g_reload_bind[kReloadHeight];
  g_reload_stats.scanned.census_compressed = compressed.size();
  for (const auto &cached : compressed) {
    const auto rid = cached.first;
    if (registry_lookup(rid, nullptr) || mirror_instance().knows_texture(rid) || is_refused(rid) ||
        !loader || !ctex_tag || !residual_binds) continue;
    OwnedString path(cached.second);
    const GDExtensionConstTypePtr args[] = {path.data};
    RefSlot res;
    ptrcall(kLoaderGetCachedRef, loader, args, &res.slot);
    void *obj = res.object();
    if (!obj || !g_iface.object_cast_to(obj, ctex_tag) || get_rid(kResourceGetRid, obj) != rid) continue;
    Shape expected;
    g_iface.object_method_bind_ptrcall(g_reload_bind[kReloadWidth], obj, nullptr, &expected.width);
    g_iface.object_method_bind_ptrcall(g_reload_bind[kReloadHeight], obj, nullptr, &expected.height);
    if (expected.width == 1 && expected.height == 1) continue;
    const Shape dummy = creation_shape(rid);
    if (dummy.width != 1 || dummy.height != 1 || dummy.format != 0 || dummy.mipmaps) continue;
    ++g_reload_stats.candidates.residual;
    ReloadEntry e;
    e.rid = rid;
    e.cause = ReloadCause::Residual;
    e.record = expected;  // The resource exposes dimensions only; the loaded image supplies format.
    if (!binds) {
      reload_refuse(std::move(e), ReloadRefusal::Failed, "binds");
      continue;
    }
    Builtin load_path(GDEXTENSION_VARIANT_TYPE_STRING);
    g_iface.object_method_bind_ptrcall(g_reload_bind[kReloadLoadPath], obj, nullptr, load_path.ptr());
    e.path = utf8_of(load_path.ptr());
    if (e.path.size() < 5 || e.path.compare(e.path.size() - 5, 5, ".ctex") != 0)
      reload_refuse(std::move(e), ReloadRefusal::EvictedUnverifiable);
    else reload_one(std::move(e), load_path.ptr(), false, false);
  }
  std::lock_guard<std::mutex> lock(g_res_mutex);
  g_reload_stats.reload_us = (now_ns() - t0) / 1000;
  return g_reload_stats;
}

EvictDrainResult adopt_evict_drain(std::size_t max, std::uint64_t frame) {
  const auto t0 = now_ns();
  auto &stats = evict_stats();
  std::vector<EvictEntry> batch;
  evict_queue().take(max, &batch);
  EvictDrainResult result;
  result.examined = batch.size();
  const auto skip = [&stats](EvictSkip why, std::size_t count = 1) {
    stats.skipped[static_cast<std::size_t>(why)] += count;
  };
  const auto finish = [&]() {
    stats.examined += batch.size();
    ++stats.drains;
    result.us = (now_ns() - t0) / 1000;
    stats.drain_us_total += result.us;
    stats.drain_us_max = std::max(stats.drain_us_max, result.us);
    stats.queue = evict_queue().counts();
    return result;
  };
  if (!reload_binds_ready()) {
    stats.skipped[static_cast<std::size_t>(EvictSkip::NoImage)] += batch.size();
    return finish();
  }
  struct Candidate {
    EvictEntry entry;
    std::unique_ptr<RefSlot> image;
    void *object;
    RegistryTextureRecord record;
    std::int64_t data_bytes;
    bool armed;
    std::string path;
    std::size_t notifications = 1;
  };
  std::vector<Candidate> candidates;
  std::map<std::uint64_t, std::size_t> candidate_by_rid;
  void *server = singleton_object("RenderingServer");
  for (const auto &e : batch) {
    // Repeated notifications share one shrink and its eventual outcome.
    const auto duplicate = candidate_by_rid.find(e.rid);
    if (duplicate != candidate_by_rid.end()) {
      ++candidates[duplicate->second].notifications;
      continue;
    }
    RegistryTextureRecord rec;
    const bool registered = registry_texture(e.rid, &rec);
    const std::string path = rec.path ? utf8_of(rec.path.get()) : std::string();
    const bool streaming = mirror_enabled();
    const bool known = streaming && mirror_instance().knows_texture(e.rid);
    const auto record_decision = evict_record_decision({
        registered, rec.kind == RegistryKind::Texture2d, rec.released, rec.facts.known,
        rec.facts.format, rec.edited, reload_path_valid(path), streaming, known});
    if (record_decision != EvictSkip::None) {
      if (record_decision == EvictSkip::ArmedUnheld) evict_queue().park(e);
      skip(record_decision);
      continue;
    }
    auto image = std::make_unique<RefSlot>();
    const GDExtensionConstTypePtr args[] = {&e.rid};
    if (server) ptrcall(kRsTexture2dGet, server, args, &image->slot);
    void *obj = image->object();
    const auto shape = shape_of(obj);
    std::int64_t data_bytes = -1;
    if (obj) g_iface.object_method_bind_ptrcall(g_reload_bind[kReloadDataSize], obj, nullptr, &data_bytes);
    const auto image_decision = evict_image_decision({
        obj != nullptr, shape.width, shape.height, shape.format, shape.mipmaps, data_bytes,
        rec.facts.width, rec.facts.height, rec.facts.format, rec.facts.mipmaps});
    if (image_decision != EvictSkip::None) { skip(image_decision); continue; }
    candidate_by_rid.emplace(e.rid, candidates.size());
    candidates.push_back({e, std::move(image), obj, std::move(rec), data_bytes, streaming, path});
  }
  if (!candidates.empty()) {
    Builtin bytes(GDEXTENSION_VARIANT_TYPE_PACKED_BYTE_ARRAY);
    const std::int64_t one = 1, format = 0;
    const std::uint8_t mipmaps = 0;
    const GDExtensionConstTypePtr resize_args[] = {&one};
    std::int64_t error = 0;
    g_reload_bytes_resize(bytes.ptr(), resize_args, &error, 1);
    auto *dest = error == 0 ? g_reload_bytes_index(bytes.ptr(), 0) : nullptr;
    if (!dest) {
      for (const auto &c : candidates) skip(EvictSkip::ShrinkFailed, c.notifications);
      candidates.clear();
      return finish();
    }
    *dest = 0;
    const GDExtensionConstTypePtr set_args[] = {&one, &one, &mipmaps, &format, bytes.ptr()};
    // Only the in-place shrinks run between the RSS reads; all candidates and bytes are ready.
    const auto before = stats.rss_test ? anon_reading().bytes : -1;
    for (const auto &c : candidates) {
      g_iface.object_method_bind_ptrcall(g_reload_bind[kReloadSetData], c.object, set_args, nullptr);
    }
    const auto after = stats.rss_test ? anon_reading().bytes : -1;
    if (stats.rss_test) {
      ++stats.rss_batches;
      if (before >= 0 && after >= 0 && before > after)
        stats.rss_freed_bytes += static_cast<std::uint64_t>(before - after);
    }
    for (const auto &c : candidates) {
      const auto shape = shape_of(c.object);
      if (shape.width != 1 || shape.height != 1 || shape.format != 0 || shape.mipmaps) {
        skip(EvictSkip::ShrinkFailed, c.notifications); continue;
      }
      if (!registry_texture_set_released(c.entry.rid, true)) {
        skip(EvictSkip::FreedDuring, c.notifications); continue;
      }
      skip(EvictSkip::AlreadyReleased, c.notifications - 1);
      ++result.released;
      ++stats.released;
      stats.released_bytes += c.data_bytes;
      stats.released_armed += c.armed;
      stats.lifetime_frames_max = std::max(stats.lifetime_frames_max, frame - c.entry.frame);
      if (stats.rss_test) stats.rss_measured_bytes += c.data_bytes;
      if (stats.releases.size() < kEvictReleaseRecordCap) {
        const auto &f = c.record.facts;
        stats.releases.push_back({c.entry.rid, frame, c.entry.frame, f.format, f.width, f.height,
                                  c.data_bytes, f.mipmaps, c.armed, c.path});
      } else ++stats.releases_dropped;
    }
  }
  // Drop the image and path references before accounting the drain's whole cost.
  candidates.clear();
  return finish();
}

HtrRestoreStats adopt_htr_restore(AdoptFault f, bool root_finalized) {
  HtrRestoreStats stats;
  if (!registry_on()) { stats.skipped = "registry-off"; return stats; }
  std::vector<RegistryTextureRecord> records;
  registry_textures(&records);
  std::vector<RegistryTextureRecord> candidates;
  for (auto &record : records) {
    if (!record.released || !record.facts.known) continue;
    // Shutdown must not even decode a held engine String.
    if (!root_finalized && record.path && reload_path_valid(decode_string(record.path.get()))) continue;
    candidates.push_back(std::move(record));
  }
  stats.candidates = candidates.size();
  if (root_finalized) { stats.skipped_shutdown = stats.candidates; return stats; }
  if (f == AdoptFault::SkipHtrRestore) { stats.skipped_fault = stats.candidates; return stats; }
  if (!g_res_dummy_host.load(std::memory_order_relaxed)) {
    stats.skipped = "not-dummy-host"; return stats;
  }
  if (candidates.empty()) return stats;
  if (!reload_binds_ready()) { stats.unavailable = stats.candidates; return stats; }
  void *server = singleton_object("RenderingServer");
  for (const auto &record : candidates) {
    PayloadPtr body;
    if (!mirror_instance().texture_source_body(record.rid, record.facts.format, &body)) {
      ++stats.unavailable; continue;
    }
    const auto identity = identity_of(body, InflateSite::Restore);
    Grt1View view;
    const Shape expected{record.facts.width, record.facts.height, record.facts.format, record.facts.mipmaps};
    if (!identity || !parse_grt1(identity->data(), identity->size(), &view) ||
        !reload_verify(view.shape, expected, true)) {
      ++stats.mismatch; continue;
    }
    RefSlot image;
    const GDExtensionConstTypePtr get_args[] = {&record.rid};
    if (server) ptrcall(kRsTexture2dGet, server, get_args, &image.slot);
    if (!image.object()) { ++stats.unavailable; continue; }
    const Shape current = reload_shape(shape_of(image.object()));
    if (current.width != 1 || current.height != 1 || current.format != 0 || current.mipmaps) {
      ++stats.not_placeholder; continue;
    }
    Builtin bytes(GDEXTENSION_VARIANT_TYPE_PACKED_BYTE_ARRAY);
    const int64_t size = static_cast<int64_t>(view.data_length);
    const GDExtensionConstTypePtr resize_args[] = {&size};
    int64_t error = 0;
    g_reload_bytes_resize(bytes.ptr(), resize_args, &error, 1);
    auto *dest = error == 0 ? g_reload_bytes_index(bytes.ptr(), 0) : nullptr;
    if (!dest) { ++stats.unavailable; continue; }
    std::memcpy(dest, identity->data() + view.data_offset, view.data_length);
    const uint8_t mipmaps = expected.mipmaps;
    const GDExtensionConstTypePtr set_args[] = {
        &expected.width, &expected.height, &mipmaps, &expected.format, bytes.ptr()};
    g_iface.object_method_bind_ptrcall(g_reload_bind[kReloadSetData], image.object(), set_args, nullptr);
    if (!reload_verify(reload_shape(shape_of(image.object())), expected, true)) {
      ++stats.mismatch; continue;
    }
    registry_texture_set_released(record.rid, false);
    ++stats.restored;
  }
  return stats;
}

ReloadStats adopt_reload_finish() {
  RidMap<std::unique_ptr<RefSlot>> dropped;
  ReloadStats stats;
  {
    std::lock_guard<std::mutex> lock(g_res_mutex);
    g_reload_stats.dropped_unreferenced += g_reload_sources.size();
    std::swap(dropped, g_reload_sources);
    g_reload_stats.final = true;
    g_reload_stats.sources_balanced = g_reload_sources.empty() &&
        g_reload_stats.reloaded == g_reload_stats.adopted_from_reload +
            g_reload_stats.dropped_unreferenced + g_reload_stats.dropped_freed + g_reload_stats.dropped_stale;
    stats = g_reload_stats;
  }
  return stats;
}

std::size_t adopt_reload_sources_held() {
  std::lock_guard<std::mutex> lock(g_res_mutex);
  return g_reload_sources.size();
}

std::string adopt_reload_json(std::uint64_t arm_index, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(g_res_mutex);
  g_reload_stats.arm_index = arm_index;
  g_reload_stats.frame = frame;
  return reload_json(g_reload_stats, g_reload_entries, g_reload_entries_dropped);
}

void node_map_disconnect();  // G8m, below

void adopt_resources_end() {
  // Pairs with post-increment admission reads and inflight_ready's seq_cst counter poll.
  g_res_active.store(false, std::memory_order_seq_cst);
  g_vp_live.store(false, std::memory_order_seq_cst);  // VS2: the node route ends with the stream
  stage_end();
  node_map_disconnect();  // G8m: the SceneTree.node_added callable leaves with the stream
}

bool adopt_resources_active() {
  return g_res_active.load(std::memory_order_seq_cst) && !hooks_offmain_standby();
}


void adopt_stage_begin(std::uint64_t budget_us, std::uint64_t arm_ns,
                       std::uint64_t (*clock)()) {
  stage_end();
  std::lock_guard<std::mutex> lock(g_stage_mutex);
  g_stage_stats = AdoptStageStats();
  g_stage_stats.budget_us = budget_us;
  g_stage_clock = clock;
  g_stage_arm_ns = arm_ns;
  g_stage_first_drain = true;
  g_stage_on = true;
}

bool adopt_stage_holds_publish() {
  std::lock_guard<std::mutex> lock(g_stage_mutex);
  return g_stage_on && (!g_stage_pending.empty() || g_census_wanted.load(std::memory_order_relaxed));
}

void adopt_stage_published() {
  const auto now = stage_now();
  std::lock_guard<std::mutex> lock(g_stage_mutex);
  if (!g_stage_on || g_stage_first_drain || !g_stage_pending.empty() ||
      g_census_wanted.load(std::memory_order_relaxed)) return;
  g_stage_stats.arm_to_first_publish_us = (now - g_stage_arm_ns) / 1000;
  g_stage_on = false;  // subsequent first references retain synchronous steady-state adoption
}

AdoptStageStats adopt_stage_stats() {
  std::lock_guard<std::mutex> lock(g_stage_mutex);
  auto stats = g_stage_stats;
  stats.pending = g_stage_pending.size();
  return stats;
}

AdoptResourceStats adopt_resource_stats() {
  std::lock_guard<std::mutex> lock(g_res_mutex);
  AdoptResourceStats out = g_res_stats;
  out.refused_live = static_cast<std::uint32_t>(g_refused.size());
  return out;
}

namespace {

// materialize()'s main-thread handlers (LAR6): the gates every family shares (a null RID, adoption
// inactive or faulted off, the mirror off), a known RID, a refused RID and the off-main queue are
// materialize's; these hold what each family adds.
void ref_texture(std::uint64_t rid, TextureProof proof = TextureProof::Unknown) {
  t_res_inside = true;
  materialize_texture(rid, proof);
  t_res_inside = false;
}

void ref_mesh(std::uint64_t rid) {
  t_res_inside = true;
  adopt_mesh_locked_out(rid);
  t_res_inside = false;
}

}  // namespace

// LAR2's sabotage only (registry-mm-stride): PM9's format guess from the buffer's per-instance
// stride ((3d ? 12 : 8) + 4 x colors + 4 x custom). The ambiguous strides prefer the 2D reading,
// and colors over custom, so 2d + custom (12) and 3d (12) read as 2d + colors, and 3d + one of
// them (16) as 2d + both. The honest adoption never guesses: the registry recorded the allocation.
bool stride_guess_sabotage(std::int32_t instances, std::size_t floats, std::int32_t *format,
                           bool *colors, bool *custom) {
  *format = 0;
  *colors = false;
  *custom = false;
  if (instances <= 0) {
    return true;
  }
  if (floats % static_cast<std::size_t>(instances) != 0) {
    return false;
  }
  switch (floats / static_cast<std::size_t>(instances)) {
  case 8:
    return true;
  case 12:
    *colors = true;
    return true;
  case 16:
    *colors = true;
    *custom = true;
    return true;
  case 20:
    *format = 1;
    *colors = true;
    *custom = true;
    return true;
  default:
    return false;
  }
}

// Why a multimesh adoption refused (AdoptResourceStats' typed counters).
enum class MultimeshRefusal { None, Preload, EditedDummy, Buffer };

// a multimesh is adopted from the registry's
// recorded allocation, mesh, visible count and custom AABB -- exact on every renderer, where the
// getters answer 0 / RID() / AABB() on the dummy -- with the buffer from multimesh_get_buffer
// (payload-sized, so never recorded). PM9's stride guess and its read of the drawing node's
// MultiMesh are gone:
//   - not registered (created before the hooks: a load-late arm, or GRC_ADOPT_FAULT=registry-off):
//     refused, typed `preload-multimesh` (F1: a guessed format is worse than a refusal);
//   - on the dummy host, edited per instance since its last buffer (`edited`): the dummy dropped
//     those setters, so the getter is stale; refused, typed (O3);
//   - a buffer of the allocation's size: adopted with it (GLES3 always, the dummy after a
//     set_buffer); an empty one on the dummy (never set): the allocation's zeros, which is what
//     the engine holds; any other size: refused, typed `buffer`.
void adopt_multimesh_locked_out(std::uint64_t rid) {
  const std::uint64_t t0 = now_ns();
  rs::RegistryMultimesh reg;
  MultimeshRefusal refusal = MultimeshRefusal::None;
  bool adopted = false;
  if (!registry_multimesh(rid, &reg)) {
    refusal = MultimeshRefusal::Preload;
  } else if (g_res_dummy_host.load(std::memory_order_relaxed) && reg.edited) {
    refusal = MultimeshRefusal::EditedDummy;
  } else {
    void *rs_singleton = singleton_object("RenderingServer");
    if (rs_singleton == nullptr) {
      return;
    }
    const GDExtensionConstTypePtr a1[1] = {&rid};
    Builtin buffer(GDEXTENSION_VARIANT_TYPE_PACKED_FLOAT32_ARRAY);
    ptrcall(kRsMultimeshGetBuffer, rs_singleton, a1, buffer.ptr());
    std::vector<float> floats;
    {
      const std::uint8_t *cow = nullptr;
      std::memcpy(&cow, buffer.data + 8, sizeof(cow));
      const std::int64_t count = cowdata_size(cow);
      if (cow != nullptr && count > 0) {
        const float *data = reinterpret_cast<const float *>(cow);
        floats.assign(data, data + count);
      }
    }
    const std::size_t expected =
        static_cast<std::size_t>(reg.instances) *
        static_cast<std::size_t>(rs::registry_multimesh_stride(reg.format, reg.colors, reg.custom));
    if (floats.empty() && expected > 0 && g_res_dummy_host.load(std::memory_order_relaxed)) {
      floats.assign(expected, 0.0f);  // the dummy keeps no buffer until a set_buffer
    }
    Mirror::MultimeshAdopt adopt;
    adopt.instances = reg.instances;
    adopt.format = reg.format;
    adopt.colors = reg.colors;
    adopt.custom = reg.custom;
    adopt.indirect = reg.indirect;
    if (!g_res_dummy_host.load(std::memory_order_relaxed)) {
      // Detached tracking retains allocation flags and mesh only. These getters recover edits
      // made while detached without retaining instance-sized state or touching the host buffer.
      std::int64_t visible = -1;
      ptrcall(kRsMultimeshGetVisibleInstances, rs_singleton, a1, &visible);
      reg.visible = static_cast<std::int32_t>(visible);
      ptrcall(kRsMultimeshGetCustomAabb, rs_singleton, a1, reg.custom_aabb.data());
    }
    adopt.visible = reg.visible;
    adopt.mesh = reg.mesh;
    adopt.custom_aabb = reg.custom_aabb;
    bool ok = floats.size() == expected;
    if (fault() == AdoptFault::RegistryMmStride) {
      // The sabotage: the recorded format ignored, PM9's guess from the buffer's stride instead.
      ok = stride_guess_sabotage(reg.instances, floats.size(), &adopt.format, &adopt.colors,
                                 &adopt.custom);
    }
    adopt.buffer = std::move(floats);
    if (!ok) {
      refusal = MultimeshRefusal::Buffer;
    } else {
      materialize(reg.mesh, RefKind::Mesh);  // G8r: the multimesh's mesh, before the entry links it
      adopted = hooks_adopt_multimesh(rid, std::move(adopt));
    }
  }
  std::lock_guard<std::mutex> lock(g_res_mutex);
  if (adopted) {
    ++g_res_stats.multimeshes;
  } else if (refuse_locked(rid, Refusal::Multimesh)) {
    // Refused once: a refused multimesh is never read back again this stream (the buffer read is
    // a GPU stall on GLES3 and blocks the main thread on a threaded RenderingServer).
    ++g_res_stats.multimeshes_refused;
    if (refusal == MultimeshRefusal::Preload) {
      ++g_res_stats.refused_preload_multimesh;
    } else if (refusal == MultimeshRefusal::EditedDummy) {
      ++g_res_stats.refused_mm_edited_dummy;
    } else if (refusal == MultimeshRefusal::Buffer) {
      ++g_res_stats.refused_mm_buffer;
    }
  }
  g_res_stats.lookup_ns += now_ns() - t0;
}

// Forgets a freed RID's per-stream refusal (a RID value the engine hands out again starts fresh,
// and the map does not grow with freed resources) and cancels its off-main queue entry (LAR6: the
// drain must not read a freed RID's getter). The registry's own free tap erases its entry.
void adopt_resource_freed(std::uint64_t rid) {
  if (hooks_offmain_standby()) return;
  if (rid == 0) {
    return;
  }
  if (g_vp_live.load(std::memory_order_seq_cst) || g_res_active.load(std::memory_order_seq_cst)) {
    // VS2: a freed canvas item leaves the node map (RIDs are never reused, so its entry would
    // otherwise stay for the stream; a viewports-only stream has no prune). TAG-only streams
    // keep their own prune (tag_prune_map).
    std::lock_guard<std::mutex> lock(g_node_mutex);
    if (g_item_nodes.erase(rid) != 0) g_tag_entered.erase(rid);
  }
  if (!g_res_active.load(std::memory_order_seq_cst)) {
    return;
  }
  std::unique_ptr<RefSlot> dropped;
  WarmEntry dropped_warm;
  bool warm_present = false;
  bool warm_cancelled = false;
  {
    std::lock_guard<std::mutex> lock(g_res_mutex);
    g_texture_proofs.erase(rid);
    g_canvas_resource_rids.erase(rid);
    g_texture_draw_items.erase(rid);
    warm_present = g_warm.find(rid) != g_warm.end();
    const auto refused = g_refused.find(rid);
    if (refused != g_refused.end()) {
      if (refused->second == Refusal::Texture)
        g_refused_textures.fetch_sub(1, std::memory_order_release);
      g_refused.erase(refused);
    }
    auto it = g_reload_sources.find(rid);
    if (it != g_reload_sources.end()) {
      dropped = std::move(it->second);
      g_reload_sources.erase(it);
      ++g_reload_stats.dropped_freed;
    }
  }
  if (warm_present) {
#ifdef GRC_ADOPT_TEST
    extern void adopt_test_before_warm_free_classify();
    adopt_test_before_warm_free_classify();
#endif
    const bool known = mirror_instance().knows_texture(rid);
    std::lock_guard<std::mutex> lock(g_res_mutex);
    const auto warm = g_warm.find(rid);
    if (warm != g_warm.end()) {
      dropped_warm = std::move(warm->second);
      g_warm.erase(warm);
      if (dropped_warm.body.task && dropped_warm.body.task->claim.cancel()) {
        ++g_warm_stats.cancelled_freed;
        warm_cancelled = true;
      }
      if (known) ++g_warm_stats.discarded_superseded;
      else ++g_warm_stats.discarded_freed;
      if (dropped_warm.source == WarmSource::Reload) ++g_reload_stats.dropped_freed;
    }
  }
  if (warm_cancelled) {
    dropped_warm.body.task->drop_source();
    warm_counters().note_cancel(warm_now_ns());
  }
  {
    std::lock_guard<std::mutex> lock(g_stage_mutex);
    g_stage_pending.erase(rid);
  }
  bool cancelled = false;
  if (g_queue_nonempty.load(std::memory_order_acquire)) {
    std::lock_guard<std::mutex> lock(g_queue_mutex);
    const auto it = g_queued.find(rid);
    if (it != g_queued.end() && it->second != 0) {
      it->second = 0;
      cancelled = true;
    }
  }
  if (cancelled) {
    std::lock_guard<std::mutex> lock(g_res_mutex);
    ++g_res_stats.offmain_dropped;
  }
  adopt_emitters_forget(rid);
}

bool adopt_texture_refused(std::uint64_t rid) {
  if (g_refused_textures.load(std::memory_order_acquire) == 0) return false;
  if (hooks_offmain_standby() || !g_res_active.load(std::memory_order_seq_cst)) return false;
  std::lock_guard<std::mutex> lock(g_res_mutex);
  const auto it = g_refused.find(rid);
  return it != g_refused.end() && it->second == Refusal::Texture;
}

void adopt_texture_recovered(std::uint64_t rid, RecoverPath path, std::uint64_t frame,
                             const RecoverInfo &info) {
  if (g_refused_textures.load(std::memory_order_acquire) == 0) return;
  std::lock_guard<std::mutex> lock(g_res_mutex);
  const auto it = g_refused.find(rid);
  if (it == g_refused.end() || it->second != Refusal::Texture) return;
  g_refused.erase(it);
  g_refused_textures.fetch_sub(1, std::memory_order_release);
  ++g_refusal_counts.recovered;
  if (path == RecoverPath::Replace) {
    ++g_refusal_counts.recovered_replace;
    ++g_res_stats.textures;
    ++g_res_stats.textures_current;
  } else ++g_refusal_counts.recovered_update;
  for (auto &record : g_refusal_records) {
    if (record.rid != rid || record.recovered) continue;
    record.recovered = true;
    record.recovered_path = path == RecoverPath::Replace ? "replace" : "update";
    record.recovered_frame = frame;
    record.recover = info;
    break;
  }
}

std::string adopt_refusals_json(std::uint64_t arm, std::uint64_t frame) {
  std::vector<RefusalRecord> records;
  RefusalCounts counts;
  std::uint64_t dropped = 0;
  {
    std::lock_guard<std::mutex> lock(g_res_mutex);
    records = g_refusal_records;
    counts = g_refusal_counts;
    counts.refused = g_res_stats.textures_refused;
    counts.refused_no_image = g_res_stats.refused_no_image;
    dropped = g_refusal_records_dropped;
  }
  for (auto &record : records) {
    if (!record.recovered)
      record.deps = mirror_instance().recover_dependents(record.rid, kRefusalDependentsCap);
  }
  auto index = mirror_instance().recover_report(kRecoverUnresolvedCap);
  {
    std::lock_guard<std::mutex> lock(g_res_mutex);
    for (auto &entry : index.unresolved) {
      const auto it = g_refused.find(entry.rid);
      entry.refused = it != g_refused.end() && it->second == Refusal::Texture;
    }
  }
  return refusals_json(records, dropped, counts, index, arm, frame);
}

bool adopt_from_update_begin() {
  if (hooks_offmain_standby()) return false;
  if (!g_res_active.load(std::memory_order_seq_cst) || fault() == AdoptFault::NoResources) {
    return false;
  }
  std::lock_guard<std::mutex> lock(g_res_mutex);
  ++g_res_stats.textures;
  ++g_res_stats.textures_current;
  ++g_res_stats.from_update;
  return true;
}


// ===================================================================== G8m: materials, shaders
//
//  and rs_adopt.h. Everything below runs on the main thread (at arm
// and in the frame callback, before the transaction is formed), never under a hook lock: the
// hooks_adopt_* calls take the hooks' own locks. The node map is the one structure another thread
// (a node_added emitted off the main thread) may write; g_node_mutex guards it.

// FOG-U: the kind and component count of a GLSL scalar/vector type (sampler/matrix/other -> None).
void uniform_type(const std::string &type, UniformDecl *decl) {
  const bool vec = type.rfind("vec", 0) == 0 || type.rfind("ivec", 0) == 0 ||
                   type.rfind("uvec", 0) == 0 || type.rfind("bvec", 0) == 0;
  if (vec && type.size() >= 4) {
    const char c = type[type.size() - 1];
    decl->kind = UniformDecl::Kind::Vector;
    decl->components = c >= '2' && c <= '4' ? c - '0' : 0;
    if (decl->components == 0) decl->kind = UniformDecl::Kind::None;
    return;
  }
  if (type == "float") {
    decl->kind = UniformDecl::Kind::Float;
    decl->components = 1;
  } else if (type == "int" || type == "uint") {
    decl->kind = UniformDecl::Kind::Int;
    decl->components = 1;
  } else if (type == "bool") {
    decl->kind = UniformDecl::Kind::Bool;
    decl->components = 1;
  } else {
    decl->kind = UniformDecl::Kind::None;
    decl->components = 0;
  }
}

// FOG-U: whether `token` starts a numeric literal (the tokenizer keeps digits and dots together).
bool uniform_number(const std::string &token) {
  if (token.empty()) return false;
  const char c = token[0];
  return c == '.' || (c >= '0' && c <= '9');
}

// FOG-U: the default literal of a declaration, from tokens[j] (just after `=`) up to `;` or `:`.
void uniform_default(UniformDecl *decl, const std::vector<std::string> &tokens, std::size_t j) {
  if (j >= tokens.size() || decl->components <= 0) return;
  if (tokens[j] == "true" || tokens[j] == "false") {
    decl->has_default = true;
    decl->default_[0] = tokens[j] == "true" ? 1.0f : 0.0f;
    return;
  }
  // A `vecN(...)` / `ivecN(...)` constructor: one number splats, N numbers fill.
  const bool ctor = tokens[j].rfind("vec", 0) == 0 || tokens[j].rfind("ivec", 0) == 0 ||
                    tokens[j].rfind("uvec", 0) == 0 || tokens[j].rfind("bvec", 0) == 0;
  if (ctor && j + 1 < tokens.size() && tokens[j + 1] == "(") {
    std::vector<float> nums;
    for (std::size_t p = j + 2; p < tokens.size() && tokens[p] != ")" && tokens[p] != ";" &&
                              tokens[p] != ":";
         ++p) {
      if (uniform_number(tokens[p])) nums.push_back(std::strtof(tokens[p].c_str(), nullptr));
    }
    if (nums.empty()) return;
    decl->has_default = true;
    for (std::int32_t c = 0; c < decl->components; ++c) {
      decl->default_[c] = nums.size() == 1 ? nums[0] : nums[static_cast<std::size_t>(c) % nums.size()];
    }
    return;
  }
  if (uniform_number(tokens[j])) {
    decl->has_default = true;
    const float v = std::strtof(tokens[j].c_str(), nullptr);
    for (int c = 0; c < 4; ++c) decl->default_[c] = v;
  }
}

std::vector<UniformDecl> scan_uniforms(const std::string &code) {
  std::vector<UniformDecl> out;
  std::vector<std::string> tokens;
  const std::size_t n = code.size();
  std::size_t i = 0;
  const auto ident_start = [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
  };
  const auto ident_char = [&](char c) { return ident_start(c) || (c >= '0' && c <= '9'); };
  while (i < n) {
    const char c = code[i];
    if (c == '/' && i + 1 < n && code[i + 1] == '/') {
      while (i < n && code[i] != '\n') ++i;
      continue;
    }
    if (c == '/' && i + 1 < n && code[i + 1] == '*') {
      const std::size_t end = code.find("*/", i + 2);
      i = end == std::string::npos ? n : end + 2;
      continue;
    }
    if (ident_start(c)) {
      std::size_t j = i + 1;
      while (j < n && ident_char(code[j])) ++j;
      tokens.push_back(code.substr(i, j - i));
      i = j;
      continue;
    }
    // FOG-U: keep a numeric literal (digits and dots) as one token, so `0.0`/`1.0` parse as a
    // single default rather than `0`, `.`, `0`.
    if ((c >= '0' && c <= '9') || (c == '.' && i + 1 < n && code[i + 1] >= '0' && code[i + 1] <= '9')) {
      std::size_t j = i;
      while (j < n && ((code[j] >= '0' && code[j] <= '9') || code[j] == '.')) ++j;
      tokens.push_back(code.substr(i, j - i));
      i = j;
      continue;
    }
    if (c != ' ' && c != '\t' && c != '\n' && c != '\r') {
      tokens.push_back(std::string(1, c));
    }
    ++i;
  }
  for (std::size_t k = 0; k < tokens.size(); ++k) {
    if (tokens[k] != "uniform") continue;
    if (k > 0 && (tokens[k - 1] == "instance" || tokens[k - 1] == "global")) continue;
    std::size_t t = k + 1;
    if (t < tokens.size() &&
        (tokens[t] == "lowp" || tokens[t] == "mediump" || tokens[t] == "highp")) {
      ++t;
    }
    if (t + 1 >= tokens.size() || !ident_start(tokens[t][0]) || !ident_start(tokens[t + 1][0])) {
      continue;
    }
    UniformDecl decl;
    decl.name = tokens[t + 1];
    const std::string &type = tokens[t];
    decl.sampler = type.rfind("sampler", 0) == 0 || type.rfind("isampler", 0) == 0 ||
                   type.rfind("usampler", 0) == 0;
    uniform_type(type, &decl);
    std::size_t j = t + 2;
    if (j < tokens.size() && tokens[j] == "[") {  // an array: no default parsed
      while (j < tokens.size() && tokens[j] != "]") ++j;
      if (j < tokens.size()) ++j;
    } else if (j < tokens.size() && tokens[j] == "=") {
      uniform_default(&decl, tokens, j + 1);
    }
    out.push_back(std::move(decl));
  }
  return out;
}

bool has_include_directive(const std::string &code) {
  std::size_t line = 0;
  while (line < code.size()) {
    std::size_t p = line;
    while (p < code.size() && (code[p] == ' ' || code[p] == '\t')) ++p;
    if (code.compare(p, 8, "#include") == 0) {
      return true;
    }
    const std::size_t next = code.find('\n', line);
    if (next == std::string::npos) break;
    line = next + 1;
  }
  return false;
}

const char *adopt_material_sabotage_name(AdoptMaterialSabotage s) {
  switch (s) {
  case AdoptMaterialSabotage::RawShaderCode: return "adopt-raw-shader-code";
  case AdoptMaterialSabotage::SkipParams: return "adopt-skip-params";
  case AdoptMaterialSabotage::None: break;
  }
  return "none";
}

namespace {

std::atomic<int> g_mat_sabotage{0};
std::mutex g_mat_mutex;  // the stats
AdoptMaterialStats g_mat_stats;
std::set<std::pair<std::uint64_t, std::uint64_t>> g_mat_refused_items;    // (item, material)
std::set<std::pair<std::uint64_t, std::uint64_t>> g_mat_refused_shaders;  // (material, shader)
// D12: a CanvasItemMaterial template shader adopted before its engine RID was named (no getter
// returns it), keyed by mode, under a key no engine RID can take (RID validators are 31-bit, so
// the top bit is never set); re-keyed to the RID the first hooked call names.
std::map<int, std::uint64_t> g_cim_synthetic;
constexpr std::uint64_t kSyntheticShader = 1ull << 63;
std::size_t g_node_prune_at = 4096;

struct MatTags {
  void *canvas_item = nullptr, *shader_material = nullptr, *cim = nullptr, *resource = nullptr,
       *control = nullptr;  // ID3
  void resolve() {
    control = Tags::tag("Control");
    canvas_item = Tags::tag("CanvasItem");
    shader_material = Tags::tag("ShaderMaterial");
    cim = Tags::tag("CanvasItemMaterial");
    resource = Tags::tag("Resource");
  }
};
MatTags g_mat_tags;

// the node map's second user, and the sabotage
// meta-before-ready's early identities (resolved in node_added, before the node's _ready).
std::atomic<bool> g_tag_active{false};
bool g_tag_before_ready = false;
void tag_resolve_early(std::uint64_t rid);

// The node_added callable (one per process; connected for a stream's lifetime).
alignas(8) unsigned char g_node_added_callable[16] = {};
bool g_node_added_made = false;
bool g_node_added_connected = false;
std::uint64_t g_node_added_tree = 0;  // the SceneTree's instance id
int g_node_added_userdata = 0;

AdoptMaterialSabotage mat_sabotage() {
  return static_cast<AdoptMaterialSabotage>(g_mat_sabotage.load(std::memory_order_acquire));
}

template <typename F>
void mat_stat(F f) {
  std::lock_guard<std::mutex> lock(g_mat_mutex);
  f(g_mat_stats);
}

// Attachment-local snapshots. Detached setters have no value tap, so detach drops these.
// Existing event hooks invalidate descriptors; only the attached parameter hook marks names dirty.
// A default texture and the proof it was adopted with, so a re-arm within the attachment replays
// the same 2D standing (the proof map itself is cleared per arm).
struct DescriptorDefault {
  RegistryDefaultTexture texture;
  TextureProof proof = TextureProof::Unknown;
};
struct ShaderDescriptor {
  std::string code;
  bool refused = false;
  std::vector<DescriptorDefault> defaults;
};
struct MaterialValues {
  std::uint64_t shader = 0;
  std::vector<std::string> names;
  std::vector<std::shared_ptr<VariantSlot>> values;
  std::set<std::string> dirty;
};
struct ServerParameter {
  std::string name;
  std::int32_t texture_count = 0;
};
std::mutex g_descriptor_mutex;
std::uint64_t g_descriptor_epoch = 0;
std::unordered_map<std::uint64_t, ShaderDescriptor> g_shader_descriptors;
std::unordered_map<std::uint64_t, std::vector<ServerParameter>> g_shader_parameters;
std::unordered_map<std::uint64_t, MaterialValues> g_material_values;

bool replay_shader_descriptor(std::uint64_t rid) {
  ShaderDescriptor descriptor;
  {
    std::lock_guard<std::mutex> lock(g_descriptor_mutex);
    const auto it = g_shader_descriptors.find(rid);
    if (it == g_shader_descriptors.end()) return false;
    descriptor = it->second;
  }
  const bool adopted = descriptor.refused
      ? hooks_adopt_shader_refused(rid, rs2::ShaderReason::ShaderAdoptInclude)
      : hooks_adopt_shader(rid, descriptor.code);
  if (adopted) {
    mat_stat([&](AdoptMaterialStats &stats) {
      ++stats.shaders;
      if (descriptor.refused) ++stats.shaders_include_refused;
    });
    for (const auto &d : descriptor.defaults) {
      hooks_adopt_default_texture(rid, d.texture.name, d.texture.texture, d.texture.index, d.proof);
      mat_stat([](AdoptMaterialStats &stats) { ++stats.default_textures; });
    }
  }
  return mirror_instance().knows_shader(rid);
}

// Never hold the descriptor mutex through an engine call or Variant destruction. An intervening
// hook advances the epoch, so a read that raced a setter cannot install a stale cached value.
template <typename Read>
std::vector<std::shared_ptr<VariantSlot>> material_values(
    std::uint64_t rid, std::uint64_t shader, const std::vector<std::string> &names, Read read) {
  MaterialValues snapshot;
  std::uint64_t epoch;
  {
    std::lock_guard<std::mutex> lock(g_descriptor_mutex);
    epoch = g_descriptor_epoch;
    const auto it = g_material_values.find(rid);
    if (it != g_material_values.end() && it->second.shader == shader && it->second.names == names)
      snapshot = it->second;
  }
  if (snapshot.values.size() != names.size()) snapshot.values.resize(names.size());
  for (std::size_t i = 0; i < names.size(); ++i) {
    if (!snapshot.values[i] || snapshot.dirty.count(names[i])) snapshot.values[i] = read(names[i]);
  }
  snapshot.shader = shader;
  snapshot.names = names;
  snapshot.dirty.clear();
  MaterialValues dropped;
  {
    std::lock_guard<std::mutex> lock(g_descriptor_mutex);
    if (epoch == g_descriptor_epoch) {
      auto &cached = g_material_values[rid];
      dropped = std::move(cached);
      cached = snapshot;
    }
  }
  return snapshot.values;
}

void adopt_instance_params(std::uint64_t item);  // G8m, below

// The RS filter/repeat an item's RS state holds (CanvasItem::_refresh_texture_filter_cache,
// canvas_item.cpp:1585-1599, :1639-1661): the scene enum's PARENT_NODE (0) inherits the parent
// item's resolved value (recursively), or the RS Default (0) without a parent item. A top-level
// item has no parent item (get_parent_item, canvas_item.cpp:547), exactly as the walk's
// effective_parent threads parent_filter / parent_repeat.
std::int32_t resolved_cache(void *item, BindId getter) {
  const std::int32_t raw = static_cast<std::int32_t>(get_int(getter, item));
  if (raw != 0 || get_bool(kItemIsTopLevel, item)) {
    return raw;
  }
  void *parent_node = get_object(kNodeGetParent, item);
  void *parent_item = parent_node != nullptr ? as(parent_node, g_item_tags.canvas_item) : nullptr;
  return parent_item != nullptr ? resolved_cache(parent_item, getter) : 0;
}

// LATE-RES (fidelity gap #5): a pre-arm CanvasItem whose RID the mirror does not know (its
// canvas_item_create happened before the arm, while the node was pooled or otherwise out of the
// tree) is adopted at its first node_added after the arm. The node is read by the walk's own
// read_item and applied by apply_adopt_plan's own apply_adopted_item, so a pooled node that
// enters the tree after the arm draws like one the walk adopted (node-class extras included).
// The item's parent arrives from the tree (get_parent), not from a walk thread: the enter-tree
// set_parent already fired before node_added (canvas_item.cpp:237-289) and, naming an unknown
// RID, was dropped under the unknown-item policy. Main thread only. Returns false when the
// mirror already knew the RID. [[maybe_unused]]: its only call is from node_added_call, which
// GCC sees as merely address-taken (the node map's callable), so it reports the otherwise-called
// helper as unused.
[[maybe_unused]] bool adopt_item_node(void *item, std::uint64_t rid, std::uint64_t frame) {
  Mirror &mirror = mirror_instance();
  if (mirror.knows_item(rid)) {
    return false;
  }
  if (g_item_tags.canvas_item == nullptr) {
    g_item_tags.resolve();
  }
  void *parent_node = get_object(kNodeGetParent, item);
  void *parent_item = parent_node != nullptr ? as(parent_node, g_item_tags.canvas_item) : nullptr;
  const std::int32_t parent_filter =
      parent_item != nullptr ? resolved_cache(parent_item, kItemGetTextureFilter) : 0;
  const std::int32_t parent_repeat =
      parent_item != nullptr ? resolved_cache(parent_item, kItemGetTextureRepeat) : 0;
  AdoptedItem a = read_item(item, item, parent_item, parent_filter, parent_repeat, g_item_tags,
                            g_item_read);
  a.rid = rid;
  AdoptStats stats;
  apply_adopted_item(mirror, a, AdoptSabotage::None, frame, &stats);
  if ((a.material != 0 || a.use_parent_material) &&
      mat_sabotage() != AdoptMaterialSabotage::SkipParams) {
    adopt_instance_params(rid);  // as adopt_materials_at_arm does for the walk's material items
  }
  return true;
}

void node_added_call(void * /*userdata*/, const GDExtensionConstVariantPtr *args,
                     GDExtensionInt count, GDExtensionVariantPtr /*ret*/,
                     GDExtensionCallError *error) {
  if (error != nullptr) {
    error->error = GDEXTENSION_CALL_OK;
  }
  OffmainGuard inflight;
  if (hooks_offmain_standby()) return;
  // VS2: viewports live keeps the map current for the node route (no adoption, no tags).
  if (g_root_finalized || count < 1 || args == nullptr ||
      !(g_res_active.load(std::memory_order_seq_cst) ||
        g_tag_active.load(std::memory_order_seq_cst) ||
        g_vp_live.load(std::memory_order_seq_cst)) ||
      g_iface.variant_get_type(const_cast<GDExtensionVariantPtr>(args[0])) !=
          GDEXTENSION_VARIANT_TYPE_OBJECT) {
    return;
  }
  void *object = nullptr;
  g_iface.get_variant_to_type_constructor(GDEXTENSION_VARIANT_TYPE_OBJECT)(
      &object, const_cast<GDExtensionVariantPtr>(args[0]));
  void *item = as(object, g_mat_tags.canvas_item);
  if (item == nullptr) {
    return;
  }
  const std::uint64_t rid = get_rid(kItemGetCanvasItem, item);
  const std::uint64_t id = static_cast<std::uint64_t>(get_int(kObjectGetInstanceId, item));
  if (rid == 0) {
    return;
  }
  {
    std::lock_guard<std::mutex> lock(g_node_mutex);
    g_item_nodes[rid] = id;
    if (g_tag_active.load(std::memory_order_seq_cst) && !g_tag_no_reentry) {
      g_tag_entered.insert(rid);
    }
  }
  // LATE-RES (gap #5): a pre-arm item not in the tree at arm (a pooled node) is adopted at its
  // first node_added after the arm, so its enter-tree and draw calls land on a known item.
  if (g_res_active.load(std::memory_order_seq_cst) && mirror_enabled() &&
      fault() != AdoptFault::NoResources && std::this_thread::get_id() == g_res_main &&
      adopt_item_node(item, rid, hooks_current_frame())) {
    mat_stat([](AdoptMaterialStats &s) { ++s.items_adopted; });
  }
  if (g_tag_before_ready && g_tag_active.load(std::memory_order_seq_cst)) {
    tag_resolve_early(rid);  // sabotage meta-before-ready: the identity before the node's _ready
  }
  if (g_res_active.load(std::memory_order_seq_cst) ||
      g_tag_active.load(std::memory_order_seq_cst)) {
    mat_stat([](AdoptMaterialStats &s) { ++s.nodes_added; });
  }
}

void *scene_tree() {
  void *engine = singleton_object("Engine");
  return engine != nullptr ? cast_to(get_object(kEngineGetMainLoop, engine), "SceneTree") : nullptr;
}

void node_map_connect() {
  void *tree = scene_tree();
  if (tree == nullptr || g_node_added_connected) {  // TAG1: adoption and TAG share one connection
    return;
  }
  if (!g_node_added_made) {
    GDExtensionCallableCustomInfo2 info;
    std::memset(&info, 0, sizeof(info));
    info.callable_userdata = &g_node_added_userdata;
    info.token = g_iface.library;
    info.call_func = &node_added_call;
    g_iface.callable_custom_create2(g_node_added_callable, &info);
    g_node_added_made = true;
  }
  StringName signal("node_added");
  const std::int64_t flags = 0;
  const GDExtensionConstTypePtr args[3] = {signal.ptr(), g_node_added_callable, &flags};
  std::int64_t result = -1;
  ptrcall(kObjectConnect, tree, args, &result);
  g_node_added_connected = result == 0;
  g_node_added_tree = static_cast<std::uint64_t>(get_int(kObjectGetInstanceId, tree));
  mat_stat([](AdoptMaterialStats &s) { s.node_map_connected = g_node_added_connected; });
}

// The adopted (or node_added) CanvasItem node of `item_rid`, null when the map has none or the
// node is gone.
void *node_of(std::uint64_t item_rid) {
  std::uint64_t id = 0;
  {
    std::lock_guard<std::mutex> lock(g_node_mutex);
    const auto it = g_item_nodes.find(item_rid);
    if (it != g_item_nodes.end()) {
      id = it->second;
    }
  }
  if (id == 0) {
    return nullptr;
  }
  void *item = as(g_iface.object_get_instance_from_id(id), g_mat_tags.canvas_item);
  return item != nullptr && get_rid(kItemGetCanvasItem, item) == item_rid ? item : nullptr;
}

// Drops the map's dead nodes once it has doubled (a long session adds and frees many nodes).
void node_map_prune() {
  std::lock_guard<std::mutex> lock(g_node_mutex);
  if (g_item_nodes.size() < g_node_prune_at) {
    return;
  }
  for (auto it = g_item_nodes.begin(); it != g_item_nodes.end();) {
    if (g_iface.object_get_instance_from_id(it->second) == nullptr) {
      g_tag_entered.erase(it->first);
      it = g_item_nodes.erase(it);
    } else {
      ++it;
    }
  }
  for (auto it = g_tag_entered.begin(); it != g_tag_entered.end();) {
    it = g_item_nodes.count(*it) == 0 ? g_tag_entered.erase(it) : std::next(it);
  }
  g_node_prune_at = std::max<std::size_t>(4096, g_item_nodes.size() * 2);
}

std::string string_of(BindId id, void *object) {
  Builtin text(GDEXTENSION_VARIANT_TYPE_STRING);
  ptrcall(id, object, nullptr, text.ptr());
  return utf8_of(text.ptr());
}

// The material a CanvasItem node holds (its own, not an inherited one), in `slot`.
void *node_material(void *node, RefSlot *slot) {
  ptrcall(kItemGetMaterial, node, nullptr, &slot->slot);
  return slot->object();
}

// Preprocess `raw` with a capture-owned temporary Shader: set_path_cache to the
// original's path (so a relative #include resolves as it did for the original; the cache entry
// stays the original's, ~Resource only unregisters itself), set_code(raw), then get_rid(), which
// reaches the hooked shader_create_from_code under the reentrancy flag. That hook records the
// preprocessed code and returns a real empty server shader without compiling the code on the
// server. Destroying the temporary frees that valid empty RID through the hooked free, passed
// straight through. True only when the hook recorded code and returned a valid RID.
bool preprocess_with_temp(const std::string &raw, const std::string &path, std::string *out) {
  ArmPhase phase(&AdoptMaterialStats::arm_shader_temp_setup_ns);
  StringName cls("Shader");
  void *temp = g_iface.classdb_construct_object2(cls.ptr());
  if (temp == nullptr) {
    return false;
  }
  std::uint64_t made = 0;
  hooks_internal_begin(out, &made);
  if (!path.empty() && fault() != AdoptFault::NoIncludePath) {
    OwnedString text(path);
    const GDExtensionConstTypePtr args[1] = {text.data};
    ptrcall(kResourceSetPathCache, temp, args, nullptr);
  }
  phase.set(&AdoptMaterialStats::arm_shader_temp_set_code_ns);
  {
    OwnedString text(raw);
    const GDExtensionConstTypePtr args[1] = {text.data};
    ptrcall(kShaderSetCode, temp, args, nullptr);
  }
  phase.set(&AdoptMaterialStats::arm_shader_temp_get_rid_ns);
  get_rid(kResourceGetRid, temp);
  phase.set(&AdoptMaterialStats::arm_shader_temp_free_ns);
  g_iface.object_destroy(temp);
  hooks_internal_end();
  return made != 0;
}

// Ensures the mirror knows the Shader resource `shader` (RID `rid`), adopting it with its
// preprocessed code (or the typed shader-adopt-include) and its default textures.
bool ensure_shader(void *shader, std::uint64_t rid) {
  ArmPhase phase(&AdoptMaterialStats::arm_shader_cached_ns);
  if (g_arm_profile) ++g_arm_profile->arm_shader_cached;
  if (rid == 0 || shader == nullptr) {
    return false;
  }
  Mirror &m = mirror_instance();
  if (m.knows_shader(rid)) {
    return true;
  }
  if (mat_sabotage() == AdoptMaterialSabotage::None && replay_shader_descriptor(rid)) return true;
  phase.set(&AdoptMaterialStats::arm_shader_get_code_ns);
  if (g_arm_profile) {
    --g_arm_profile->arm_shader_cached;
    ++g_arm_profile->arm_shader_preprocessed;
  }
  ShaderDescriptor descriptor;
  std::uint64_t epoch;
  { std::lock_guard<std::mutex> lock(g_descriptor_mutex); epoch = g_descriptor_epoch; }
  const std::string raw = string_of(kShaderGetCode, shader);
  phase.set(&AdoptMaterialStats::arm_shader_temp_setup_ns);
  std::string code;
  bool refused = false;
  if (mat_sabotage() == AdoptMaterialSabotage::RawShaderCode) {
    code = raw;  // the sabotage: get_code() as the server never received it
  } else if (!preprocess_with_temp(raw, string_of(kResourceGetPath, shader), &code)) {
    code = raw;  // no code reached the server (an empty source): what the original got too
  } else if (has_include_directive(code)) {
    refused = true;  // Q5: the preprocessor left the #include (it could not resolve it)
  }
  phase.set(&AdoptMaterialStats::arm_shader_adopt_ns);
  const bool adopted = refused
                           ? hooks_adopt_shader_refused(rid, rs2::ShaderReason::ShaderAdoptInclude)
                           : hooks_adopt_shader(rid, code);
  if (adopted) {
    mat_stat([refused](AdoptMaterialStats &s) {
      ++s.shaders;
      if (refused) ++s.shaders_include_refused;
    });
  }
  phase.set(&AdoptMaterialStats::arm_shader_defaults_ns);
  if (adopted && !refused) {
    // Shader defaults (Shader::set_default_texture_parameter): index 0 of every sampler uniform.
    for (const UniformDecl &u : scan_uniforms(code)) {
      if (!u.sampler) continue;
      RefSlot texture;
      StringName name(u.name.c_str());
      const std::int64_t index = 0;
      const GDExtensionConstTypePtr args[2] = {name.ptr(), &index};
      ptrcall(kShaderGetDefaultTextureParameter, shader, args, &texture.slot);
      const std::uint64_t tex =
          texture.object() != nullptr ? get_rid(kResourceGetRid, texture.object()) : 0;
      if (tex != 0) {
        const TextureProof proof = gl_texture_readback() ? texture_resource_proof(texture.object(), tex)
                                                          : TextureProof::Unknown;
        if (gl_texture_readback()) remember_texture_proof(tex, proof);
        descriptor.defaults.push_back({{u.name, 0, tex}, proof});
        hooks_adopt_default_texture(rid, u.name, tex, 0, proof);
        mat_stat([](AdoptMaterialStats &s) { ++s.default_textures; });
      }
    }
  }
  if (adopted && mat_sabotage() == AdoptMaterialSabotage::None) {
    descriptor.code = code;
    descriptor.refused = refused;
    std::lock_guard<std::mutex> lock(g_descriptor_mutex);
    if (epoch == g_descriptor_epoch) g_shader_descriptors[rid] = std::move(descriptor);
  }
  return m.knows_shader(rid);
}

// D12: the template shader of a CanvasItemMaterial's mode. `named` is the RID a hooked call named
// (0 when none did: an adopted material's shader RID has no getter). Returns the RID the mirror
// knows the shader by, 0 when none.
std::uint64_t ensure_cim_shader(void *cim, std::uint64_t named) {
  ArmPhase phase(&AdoptMaterialStats::arm_shader_cached_ns);
  if (g_arm_profile) ++g_arm_profile->arm_shader_cached;
  Mirror &m = mirror_instance();
  if (named != 0 && m.knows_shader(named)) {
    return named;
  }
  const int blend = static_cast<int>(get_int(kCimGetBlendMode, cim));
  const int light = static_cast<int>(get_int(kCimGetLightMode, cim));
  const bool particles = get_bool(kCimGetParticlesAnimation, cim);
  const int key = blend | (light << 4) | ((particles ? 1 : 0) << 8);
  const auto synthetic = g_cim_synthetic.find(key);
  if (synthetic != g_cim_synthetic.end() && m.knows_shader(synthetic->second)) {
    if (named == 0) {
      return synthetic->second;
    }
    m.shader_rebind(synthetic->second, named);
    g_cim_synthetic.erase(synthetic);
    return m.knows_shader(named) ? named : 0;
  }
  GDExtensionGodotVersion2 version;
  std::memset(&version, 0, sizeof(version));
  g_iface.get_godot_version2(&version);
  const std::string code = canvas_item_material_code(
      canvas_item_material_version_text(version.string != nullptr ? version.string : "",
                                        version.build != nullptr ? version.build : ""),
      blend, light, particles);
  if (code.empty()) {
    return 0;
  }
  const std::uint64_t rid = named != 0 ? named : (kSyntheticShader | static_cast<std::uint64_t>(key));
  if (hooks_adopt_shader(rid, code)) {
    mat_stat([](AdoptMaterialStats &s) {
      ++s.shaders;
      ++s.shaders_builtin;
    });
    if (named == 0) {
      g_cim_synthetic[key] = rid;
    }
    std::lock_guard<std::mutex> lock(g_descriptor_mutex);
    g_shader_descriptors[rid] = {code, false, {}};
  }
  return m.knows_shader(rid) ? rid : 0;
}

std::unique_ptr<VariantSlot> int_variant(std::int64_t value) {
  auto v = std::make_unique<VariantSlot>();
  g_iface.get_variant_from_type_constructor(GDEXTENSION_VARIANT_TYPE_INT)(v->data, &value);
  return v;
}

std::unique_ptr<VariantSlot> bool_variant(bool value) {
  auto v = std::make_unique<VariantSlot>();
  GDExtensionBool b = value ? 1 : 0;
  g_iface.get_variant_from_type_constructor(GDEXTENSION_VARIANT_TYPE_BOOL)(v->data, &b);
  return v;
}

// FOG-U: a declared default as its Variant (null when the declaration has no default or an
// unsupported kind). A Float is widened to float64, an Int to int64, a Bool to bool, a Vector to
// Vector2/3/4 of floats -- the types `material_set_param` carries.
std::unique_ptr<VariantSlot> uniform_default_variant(const UniformDecl &decl) {
  if (!decl.has_default || decl.kind == UniformDecl::Kind::None || decl.components < 1) {
    return nullptr;
  }
  auto v = std::make_unique<VariantSlot>();
  switch (decl.kind) {
    case UniformDecl::Kind::Float: {
      double value = static_cast<double>(decl.default_[0]);
      g_iface.get_variant_from_type_constructor(GDEXTENSION_VARIANT_TYPE_FLOAT)(v->data, &value);
      return v;
    }
    case UniformDecl::Kind::Int: {
      std::int64_t value = static_cast<std::int64_t>(decl.default_[0]);
      g_iface.get_variant_from_type_constructor(GDEXTENSION_VARIANT_TYPE_INT)(v->data, &value);
      return v;
    }
    case UniformDecl::Kind::Bool: {
      GDExtensionBool b = decl.default_[0] != 0.0f ? 1 : 0;
      g_iface.get_variant_from_type_constructor(GDEXTENSION_VARIANT_TYPE_BOOL)(v->data, &b);
      return v;
    }
    case UniformDecl::Kind::Vector: {
      const GDExtensionVariantType t =
          decl.components == 2   ? GDEXTENSION_VARIANT_TYPE_VECTOR2
          : decl.components == 3 ? GDEXTENSION_VARIANT_TYPE_VECTOR3
                                 : GDEXTENSION_VARIANT_TYPE_VECTOR4;
      alignas(8) float buf[4] = {decl.default_[0], decl.default_[1], decl.default_[2],
                                 decl.default_[3]};
      g_iface.get_variant_from_type_constructor(t)(v->data, buf);
      return v;
    }
    case UniformDecl::Kind::None:
      return nullptr;
  }
  return nullptr;
}

// A parameter value as the server received it: a texture Object becomes its RID
// (ShaderMaterial::set_shader_parameter, material.cpp:465-475); null when there is none to send.
std::unique_ptr<VariantSlot> server_value(std::unique_ptr<VariantSlot> v) {
  if (v->type() == GDEXTENSION_VARIANT_TYPE_NIL) {
    return nullptr;
  }
  if (v->type() != GDEXTENSION_VARIANT_TYPE_OBJECT) {
    return v;
  }
  void *object = nullptr;
  g_iface.get_variant_to_type_constructor(GDEXTENSION_VARIANT_TYPE_OBJECT)(&object, v->data);
  void *resource = as(object, g_mat_tags.resource);
  std::uint64_t rid = resource != nullptr ? get_rid(kResourceGetRid, resource) : 0;
  if (rid == 0) {
    return nullptr;
  }
  auto out = std::make_unique<VariantSlot>();
  out->texture_proof = texture_resource_proof(resource, rid);
  g_iface.get_variant_from_type_constructor(GDEXTENSION_VARIANT_TYPE_RID)(out->data, &rid);
  return out;
}

// D11/D12: adopts the Material resource `material` (RID `rid`) with its shader and parameters.
bool adopt_material_object(void *material, std::uint64_t rid, bool at_arm) {
  ArmPhase phase(&AdoptMaterialStats::arm_material_params_ns);
  if (g_arm_profile) ++g_arm_profile->arm_material_calls;
  Mirror &m = mirror_instance();
  if (m.knows_material(rid)) {
    return true;
  }
  const bool skip = mat_sabotage() == AdoptMaterialSabotage::SkipParams;
  std::uint64_t shader_rid = 0;
  std::vector<AdoptParam> params;
  std::vector<std::shared_ptr<VariantSlot>> cached_values;
  bool shader_material = false;
  if (as(material, g_mat_tags.shader_material) != nullptr) {
    shader_material = true;
    RefSlot shader;
    ptrcall(kShaderMaterialGetShader, material, nullptr, &shader.slot);
    if (shader.object() != nullptr) {
      shader_rid = get_rid(kResourceGetRid, shader.object());
      ensure_shader(shader.object(), shader_rid);
    }
    std::string code;
    if (shader_rid != 0 && !m.shader_code_of(shader_rid, &code)) {
      // shader-adopt-include: no recovered code, so the parameter names come from the source
      // (an included file's uniforms are missed; the material is unsupported through its shader).
      code = string_of(kShaderGetCode, shader.object());
    }
    if (!skip && shader_rid != 0 && !code.empty()) {
      std::set<std::string> seen;
      std::vector<std::string> names;
      for (const auto &u : scan_uniforms(code))
        if (seen.insert(u.name).second) names.push_back(u.name);
      cached_values = material_values(rid, shader_rid, names, [&](const std::string &key) {
        auto v = std::make_unique<VariantSlot>();
        StringName name(key.c_str());
        const GDExtensionConstTypePtr args[] = {name.ptr()};
        ptrcall(kShaderMaterialGetShaderParameter, material, args, v->data);
        auto sent = server_value(std::move(v));
        return sent ? std::shared_ptr<VariantSlot>(std::move(sent)) : std::make_shared<VariantSlot>();
      });
      for (std::size_t i = 0; i < names.size(); ++i) {
        if (cached_values[i]->type() != GDEXTENSION_VARIANT_TYPE_NIL)
          params.push_back({names[i], cached_values[i]->data, cached_values[i]->texture_proof});
      }
      // The cache owns the slots through hooks_adopt_material below.

    }
  } else if (as(material, g_mat_tags.cim) != nullptr) {
    {
      std::lock_guard<std::mutex> lock(g_descriptor_mutex);
      const auto it = g_material_values.find(rid);
      if (it != g_material_values.end()) shader_rid = it->second.shader;
    }
    bool shader_ready = shader_rid != 0 && m.knows_shader(shader_rid);
    if (shader_rid != 0 && !shader_ready) {
      ArmPhase shader_phase(&AdoptMaterialStats::arm_shader_cached_ns);
      if (g_arm_profile) ++g_arm_profile->arm_shader_cached;
      shader_ready = replay_shader_descriptor(shader_rid);
    }
    if (!shader_ready)
      shader_rid = ensure_cim_shader(material, 0);
    else if ((shader_rid & kSyntheticShader) != 0)
      // The arm cleared this index. A replay must register its synthetic identity so a later
      // engine RID rebinds the existing shader instead of publishing a second shader.
      g_cim_synthetic[static_cast<int>(shader_rid & ~kSyntheticShader)] = shader_rid;
    if (!skip) {
      // The three parameters CanvasItemMaterial's constructor and setters send.
      const std::vector<std::string> names = {
          "particles_anim_h_frames", "particles_anim_v_frames", "particles_anim_loop"};
      cached_values = material_values(rid, shader_rid, names, [&](const std::string &key) {
        if (key == "particles_anim_loop")
          return std::shared_ptr<VariantSlot>(bool_variant(get_bool(kCimGetParticlesAnimLoop, material)));
        return std::shared_ptr<VariantSlot>(int_variant(get_int(
            key == "particles_anim_h_frames" ? kCimGetParticlesAnimHFrames : kCimGetParticlesAnimVFrames,
            material)));
      });
      for (std::size_t i = 0; i < names.size(); ++i)
        params.push_back({names[i], cached_values[i]->data, cached_values[i]->texture_proof});
    }
  } else {
    return false;  // no recipe for this class: the hooks' unknown-material stays
  }
  if (hooks_adopt_material(rid, shader_rid, params)) {
    const std::uint32_t count = static_cast<std::uint32_t>(params.size());
    mat_stat([&](AdoptMaterialStats &s) {
      ++s.materials;
      if (shader_material) ++s.shader_materials;
      else ++s.canvas_item_materials;
      if (at_arm) ++s.at_arm;
      s.params += count;
    });
  }
  return m.knows_material(rid);
}

// a shader the registry holds, adopted from the code
// the server was given (the preprocessed code a born capture carries: no temporary Shader, no
// include to resolve) and its recorded default textures. No getter is read, so the dummy
// renderer's empty shader_get_code does not matter. True when the mirror knows the shader.
bool adopt_shader_registered(std::uint64_t rid, const rs::RegistryShader &reg) {
  Mirror &m = mirror_instance();
  if (m.knows_shader(rid)) {
    return true;
  }
  const std::string code = reg.code != nullptr ? rs::decode_string(reg.code.get()) : std::string();
  if (hooks_adopt_shader(rid, code)) {
    mat_stat([](AdoptMaterialStats &s) {
      ++s.shaders;
      ++s.shaders_registry;
    });
    for (const rs::RegistryDefaultTexture &d : reg.defaults) {
      hooks_adopt_default_texture(rid, d.name, d.texture, d.index);
      mat_stat([](AdoptMaterialStats &s) { ++s.default_textures; });
    }
  }
  return m.knows_shader(rid);
}

// A server's declared parameter names, including generated particle uniforms. This is the
// engine's list rather than a source scanner, so arrays and preprocessed declarations survive.
std::vector<ServerParameter> server_parameters(std::uint64_t shader, void *server) {
  std::uint64_t epoch;
  {
    std::lock_guard<std::mutex> lock(g_descriptor_mutex);
    const auto it = g_shader_parameters.find(shader);
    if (it != g_shader_parameters.end()) return it->second;
    epoch = g_descriptor_epoch;
  }
  Builtin list(GDEXTENSION_VARIANT_TYPE_ARRAY);
  const GDExtensionConstTypePtr args[] = {&shader};
  ptrcall(kRsShaderGetParameterList, server, args, list.ptr());
  std::vector<ServerParameter> result;
  for (std::int64_t i = 0; i < array_size(list.ptr()); ++i) {
    void *entry = g_iface.array_operator_index_const(list.ptr(), i);
    if (entry == nullptr || g_iface.variant_get_type(entry) != GDEXTENSION_VARIANT_TYPE_DICTIONARY)
      continue;
    Builtin dict(GDEXTENSION_VARIANT_TYPE_DICTIONARY);
    g_iface.get_variant_to_type_constructor(GDEXTENSION_VARIANT_TYPE_DICTIONARY)(dict.ptr(), entry);
    VariantSlot name, type;
    dict_get(dict.ptr(), "name", &name);
    dict_get(dict.ptr(), "type", &type);
    if (name.type() != GDEXTENSION_VARIANT_TYPE_STRING) continue;
    Builtin text(GDEXTENSION_VARIANT_TYPE_STRING);
    g_iface.get_variant_to_type_constructor(GDEXTENSION_VARIANT_TYPE_STRING)(text.ptr(), name.data);
    const std::string key = utf8_of(text.ptr());
    std::int64_t kind = 0;
    variant_as(&type, GDEXTENSION_VARIANT_TYPE_INT, &kind);
    if (key.empty() || kind == GDEXTENSION_VARIANT_TYPE_NIL) continue;  // group headings
    std::int32_t count = kind == GDEXTENSION_VARIANT_TYPE_OBJECT ? 1 : 0;
    result.push_back({key, count});
  }
  {
    std::lock_guard<std::mutex> lock(g_descriptor_mutex);
    if (epoch == g_descriptor_epoch) g_shader_parameters[shader] = result;
  }
  return result;
}

// Retained code covers headless and born captures. A rendered late attach reads the server's
// preprocessed code and default textures once, before the material or emitter is published.
bool materialize_shader(std::uint64_t rid) {
  ArmPhase phase(&AdoptMaterialStats::arm_shader_cached_ns);
  if (g_arm_profile) ++g_arm_profile->arm_shader_cached;
  if (rid == 0) return false;
  Mirror &m = mirror_instance();
  if (m.knows_shader(rid)) return true;
  rs::RegistryShader reg;
  if (rs::registry_on() && rs::registry_shader(rid, &reg) && reg.code != nullptr)
    return adopt_shader_registered(rid, reg);
  if (g_res_dummy_host.load(std::memory_order_relaxed))
    return rs::registry_on() && rs::registry_shader(rid, &reg) && adopt_shader_registered(rid, reg);
  if (std::this_thread::get_id() != g_res_main) return false;
  void *server = singleton_object("RenderingServer");
  if (server == nullptr) return false;
  if (replay_shader_descriptor(rid)) return true;
  phase.set(&AdoptMaterialStats::arm_shader_readback_ns);
  if (g_arm_profile) {
    --g_arm_profile->arm_shader_cached;
    ++g_arm_profile->arm_shader_readback;
  }
  ShaderDescriptor descriptor;
  std::uint64_t epoch;
  { std::lock_guard<std::mutex> lock(g_descriptor_mutex); epoch = g_descriptor_epoch; }
  Builtin code(GDEXTENSION_VARIANT_TYPE_STRING);
  const GDExtensionConstTypePtr args[] = {&rid};
  ptrcall(kRsShaderGetCode, server, args, code.ptr());
  descriptor.code = utf8_of(code.ptr());
  if (hooks_adopt_shader(rid, descriptor.code)) {
    mat_stat([](AdoptMaterialStats &s) { ++s.shaders; });
    // Lean descriptors retain indexed defaults whose array length has no public getter.
    for (const auto &d : reg.defaults) {
      const TextureProof proof = remembered_texture_proof(d.texture);
      descriptor.defaults.push_back({d, proof});
      hooks_adopt_default_texture(rid, d.name, d.texture, d.index, proof);
      mat_stat([](AdoptMaterialStats &s) { ++s.default_textures; });
    }
    for (const auto &param : server_parameters(rid, server)) {
      StringName name(param.name.c_str());
      for (std::int64_t index = 0; index < param.texture_count; ++index) {
        std::uint64_t texture = 0;
        const GDExtensionConstTypePtr defaults[] = {&rid, name.ptr(), &index};
        ptrcall(kRsShaderGetDefaultTexture, server, defaults, &texture);
        if (texture == 0) continue;
        const auto retained = std::find_if(reg.defaults.begin(), reg.defaults.end(), [&](const auto &d) {
          return d.name == param.name && d.index == index;
        });
        if (retained != reg.defaults.end()) continue;
        const TextureProof proof = remembered_texture_proof(texture);
        descriptor.defaults.push_back({{param.name, static_cast<std::int32_t>(index), texture}, proof});
        hooks_adopt_default_texture(rid, param.name, texture, static_cast<std::int32_t>(index), proof);
        mat_stat([](AdoptMaterialStats &s) { ++s.default_textures; });
      }
    }
  }
  if (m.knows_shader(rid)) {
    std::lock_guard<std::mutex> lock(g_descriptor_mutex);
    if (epoch == g_descriptor_epoch) g_shader_descriptors[rid] = std::move(descriptor);
  }
  return m.knows_shader(rid);
}

// LAR3: a material the registry holds, adopted from its recorded shader binding (the shader
// adopted first, from the registry when registered; a pre-load shader stays the mirror's pending
// reference, for the residual) and its recorded parameters (texture values adopted by
// hooks_adopt_material). No getter is read, so the dummy's NIL material_get_param does not matter.
bool adopt_material_registered(std::uint64_t rid, const rs::RegistryMaterial &reg, bool at_arm) {
  ArmPhase phase(&AdoptMaterialStats::arm_material_params_ns);
  if (g_arm_profile) ++g_arm_profile->arm_material_calls;
  Mirror &m = mirror_instance();
  if (m.knows_material(rid)) {
    return true;
  }
  if (reg.shader != 0) {
    materialize_shader(reg.shader);
  }
  std::vector<AdoptParam> params;
  std::vector<std::shared_ptr<VariantSlot>> cached_values;
  if (reg.readback && !g_res_dummy_host.load(std::memory_order_relaxed) &&
      std::this_thread::get_id() != g_res_main) return false;
  if (reg.readback && !g_res_dummy_host.load(std::memory_order_relaxed) && reg.shader != 0 &&
      mat_sabotage() != AdoptMaterialSabotage::SkipParams) {
    void *server = singleton_object("RenderingServer");
    if (server == nullptr) return false;
    std::vector<std::string> names;
    for (const auto &param : server_parameters(reg.shader, server)) names.push_back(param.name);
    cached_values = material_values(rid, reg.shader, names, [&](const std::string &key) {
      auto value = std::make_shared<VariantSlot>();
      StringName name(key.c_str());
      const GDExtensionConstTypePtr args[] = {&rid, name.ptr()};
      ptrcall(kRsMaterialGetParam, server, args, value->data);
      return value;
    });
    for (std::size_t i = 0; i < names.size(); ++i) {
      // NIL means no override. Keep the shader's default, including its default texture.
      if (cached_values[i]->type() != GDEXTENSION_VARIANT_TYPE_NIL)
        params.push_back({names[i], cached_values[i]->data, cached_values[i]->texture_proof});
    }
  } else if (mat_sabotage() != AdoptMaterialSabotage::SkipParams) {
    params.reserve(reg.params.size());
    for (const rs::RegistryParam &p : reg.params) {
      params.push_back({p.name.str(), p.value.get()});
    }
  }
  if (hooks_adopt_material(rid, reg.shader, params)) {
    const std::uint32_t count = static_cast<std::uint32_t>(params.size());
    mat_stat([&](AdoptMaterialStats &s) {
      ++s.materials;
      ++s.materials_registry;
      if (at_arm) ++s.at_arm;
      s.params += count;
    });
  }
  return m.knows_material(rid);
}

bool materialize_material(std::uint64_t rid, bool at_arm) {
  if (rid == 0) {
    return false;
  }
  if (mirror_instance().knows_material(rid)) {
    return true;
  }
  rs::RegistryMaterial reg;
  return rs::registry_on() && rs::registry_material(rid, &reg) &&
         adopt_material_registered(rid, reg, at_arm);
}

// One drain of the mirror's pending queue (rs_mirror.h take_pending_material_refs; LAR3 replaced
// G8m's epoch-gated scan). A RID the registry holds is adopted from it; anything else goes to the
// residual reader (M12-M14: the drawing item's node, its Material's and Shader's getters).
void resolve_pending_once(bool at_arm) {
  Mirror &m = mirror_instance();
  const Mirror::PendingMaterialRefs pending = m.take_pending_material_refs();
  const std::uint32_t taken =
      static_cast<std::uint32_t>(pending.items.size() + pending.materials.size());
  mat_stat([taken](AdoptMaterialStats &s) { s.pending_refs += taken; });
  for (const auto &ref : pending.items) {
    if (g_mat_refused_items.count(ref) != 0) continue;
    rs::RegistryMaterial reg;
    if (rs::registry_on() && rs::registry_material(ref.second, &reg)) {
      if (adopt_material_registered(ref.second, reg, at_arm)) {
        hooks_adopt_item_material(ref.first, ref.second);
      } else {
        g_mat_refused_items.insert(ref);
        mat_stat([](AdoptMaterialStats &s) { ++s.materials_refused; });
      }
      continue;
    }
    void *node = node_of(ref.first);
    RefSlot slot;
    void *material = node != nullptr ? node_material(node, &slot) : nullptr;
    if (material != nullptr && get_rid(kResourceGetRid, material) == ref.second &&
        adopt_material_object(material, ref.second, at_arm)) {
      hooks_adopt_item_material(ref.first, ref.second);
    } else {
      g_mat_refused_items.insert(ref);
      mat_stat([](AdoptMaterialStats &s) { ++s.materials_refused; });
    }
  }
  for (const auto &ref : pending.materials) {
    const auto key = std::make_pair(ref.material, ref.shader);
    if (g_mat_refused_shaders.count(key) != 0) continue;
    if (materialize_shader(ref.shader)) {  // LAR3: a registered shader needs no item
      hooks_adopt_material_shader(ref.material, ref.shader);
      mat_stat([](AdoptMaterialStats &s) { ++s.shaders_lazy; });
      continue;
    }
    if (ref.items.empty()) continue;  // no holder yet: its first item queues it again
    bool done = false;
    for (std::uint64_t item : ref.items) {
      void *node = node_of(item);
      RefSlot slot;
      void *material = node != nullptr ? node_material(node, &slot) : nullptr;
      if (material == nullptr || get_rid(kResourceGetRid, material) != ref.material) continue;
      std::uint64_t got = 0;
      if (as(material, g_mat_tags.shader_material) != nullptr) {
        RefSlot shader;
        ptrcall(kShaderMaterialGetShader, material, nullptr, &shader.slot);
        if (shader.object() != nullptr &&
            get_rid(kResourceGetRid, shader.object()) == ref.shader &&
            ensure_shader(shader.object(), ref.shader)) {
          got = ref.shader;
        }
      } else if (as(material, g_mat_tags.cim) != nullptr) {
        got = ensure_cim_shader(material, ref.shader);
      }
      if (got == ref.shader) {
        hooks_adopt_material_shader(ref.material, ref.shader);
        mat_stat([](AdoptMaterialStats &s) { ++s.shaders_lazy; });
        done = true;
      }
      break;
    }
    if (!done) {
      g_mat_refused_shaders.insert(key);
      mat_stat([](AdoptMaterialStats &s) { ++s.shaders_refused; });
    }
  }
}

// Drains until nothing is queued: adopting a registered material whose shader predates the load
// (the process-global CanvasItemMaterial cache) queues that shader reference, resolved in the same
// frame. Bounded: a reference is refused or resolved once, and the refused sets keep it so.
void resolve_pending(bool at_arm) {
  Mirror &m = mirror_instance();
  for (int round = 0; round < 4 && m.has_pending_material_refs(); ++round) {
    const auto start = g_arm_profile ? g_arm_clock() : 0;
    if (g_arm_profile) ++g_arm_profile->arm_resolve_rounds;
    resolve_pending_once(at_arm);
    if (g_arm_profile) g_arm_profile->arm_resolve_round_ns[round] += g_arm_clock() - start;
  }
}

bool same_value(const void *a, const void *b) {
  const DecodedParam x = decode_variant(a);
  const DecodedParam y = decode_variant(b);
  return x.status == "ok" && y.status == "ok" && x.type == y.type && x.packed == y.packed &&
         x.n == y.n && x.f == y.f && x.tex_rid == y.tex_rid;
}

// The instance parameters the server holds for an adopted item and a script set
// (canvas_item_get_instance_shader_parameter over the item's list, renderer_canvas_cull.cpp:1943,
// :1957; an unset one reads back NIL, instance_uniforms.cpp:103-108).
void adopt_instance_params(std::uint64_t item) {
  void *rs_singleton = singleton_object("RenderingServer");
  if (rs_singleton == nullptr) {
    return;
  }
  Builtin list(GDEXTENSION_VARIANT_TYPE_ARRAY);
  {
    const GDExtensionConstTypePtr args[1] = {&item};
    ptrcall(kRsCanvasItemGetInstanceShaderParameterList, rs_singleton, args, list.ptr());
  }
  const std::int64_t n = array_size(list.ptr());
  for (std::int64_t i = 0; i < n; ++i) {
    void *element = g_iface.array_operator_index_const(list.ptr(), i);
    if (element == nullptr || g_iface.variant_get_type(element) != GDEXTENSION_VARIANT_TYPE_DICTIONARY) {
      continue;
    }
    Builtin dict(GDEXTENSION_VARIANT_TYPE_DICTIONARY);
    g_iface.get_variant_to_type_constructor(GDEXTENSION_VARIANT_TYPE_DICTIONARY)(dict.ptr(), element);
    VariantSlot name_v;
    dict_get(dict.ptr(), "name", &name_v);
    std::string name;
    if (name_v.type() == GDEXTENSION_VARIANT_TYPE_STRING) {
      Builtin text(GDEXTENSION_VARIANT_TYPE_STRING);
      g_iface.get_variant_to_type_constructor(GDEXTENSION_VARIANT_TYPE_STRING)(text.ptr(), name_v.data);
      name = utf8_of(text.ptr());
    }  // PropertyInfo::operator Dictionary writes the name as a String (object.cpp)
    if (name.empty()) continue;
    VariantSlot value;
    VariantSlot fallback;
    StringName param(name.c_str());
    const GDExtensionConstTypePtr args[2] = {&item, param.ptr()};
    ptrcall(kRsCanvasItemGetInstanceShaderParameter, rs_singleton, args, value.data);
    ptrcall(kRsCanvasItemGetInstanceShaderParameterDefault, rs_singleton, args, fallback.data);
    // An unset parameter reads back its default (instance_uniforms.cpp:161-163), which no call
    // carried: skip a value that equals the default, type included.
    if (value.type() == GDEXTENSION_VARIANT_TYPE_NIL || same_value(value.data, fallback.data)) {
      continue;
    }
    hooks_adopt_instance_param(item, name, value.data);
    mat_stat([](AdoptMaterialStats &s) { ++s.instance_params; });
  }
}

}  // namespace

void node_map_disconnect_now() {
  if (!g_node_added_connected) {
    return;
  }
  g_node_added_connected = false;
  void *tree = !g_root_finalized && g_iface.object_get_instance_from_id != nullptr
                   ? g_iface.object_get_instance_from_id(g_node_added_tree)
                   : nullptr;
  if (tree != nullptr) {
    StringName signal("node_added");
    const GDExtensionConstTypePtr args[2] = {signal.ptr(), g_node_added_callable};
    ptrcall(kObjectDisconnect, tree, args, nullptr);
  }
}

// G8m: adoption's end. TAG1: the connection stays while TAG still holds the map.
void node_map_disconnect() {
  if (!g_tag_active.load(std::memory_order_seq_cst)) {
    node_map_disconnect_now();
  }
}

void adopt_materials_forget(std::uint64_t rid) {
  std::vector<MaterialValues> dropped;
  std::lock_guard<std::mutex> lock(g_descriptor_mutex);
  ++g_descriptor_epoch;
  g_shader_descriptors.erase(rid);
  g_shader_parameters.erase(rid);
  for (auto it = g_material_values.begin(); it != g_material_values.end();) {
    if (it->first == rid || it->second.shader == rid) {
      dropped.push_back(std::move(it->second));
      it = g_material_values.erase(it);
    } else ++it;
  }
}

void adopt_materials_param_changed(std::uint64_t rid, const void *name) {
  const auto key = decode_string_name(name);
  std::lock_guard<std::mutex> lock(g_descriptor_mutex);
  ++g_descriptor_epoch;
  const auto it = g_material_values.find(rid);
  if (it != g_material_values.end()) it->second.dirty.insert(key);
}

void adopt_materials_attachment_end() {
  std::unordered_map<std::uint64_t, MaterialValues> dropped;
  std::lock_guard<std::mutex> lock(g_descriptor_mutex);
  ++g_descriptor_epoch;
  g_shader_descriptors.clear();
  g_shader_parameters.clear();
  dropped.swap(g_material_values);
}

void adopt_materials_configure(AdoptMaterialSabotage sabotage) {
  {
    std::lock_guard<std::mutex> lock(g_mat_mutex);
    g_mat_stats = AdoptMaterialStats();
  }
  g_mat_sabotage.store(static_cast<int>(sabotage), std::memory_order_release);
  g_mat_refused_items.clear();
  g_mat_refused_shaders.clear();
  g_cim_synthetic.clear();
  g_node_prune_at = 4096;
  // LAR3: the mirror queues unresolved material and shader references from the walk on (the
  // mirror was enabled, and reset, just before; entry.cpp calls this before adopt_at_arm).
  mirror_instance().set_material_refs_queue(g_res_active.load(std::memory_order_acquire) &&
                                            fault() != AdoptFault::NoResources);
  // LAR4: and the emitters whose process material needs work (adopt_particles_resolve's queue).
  mirror_instance().set_ppm_queue(true);
}

AdoptMaterialStats adopt_material_stats() {
  std::lock_guard<std::mutex> lock(g_mat_mutex);
  return g_mat_stats;
}

void adopt_materials_test_clock(std::uint64_t (*clock)()) {
  g_arm_clock = clock ? clock : now_ns;
}

void adopt_materials_at_arm() {
  if (!g_res_active.load(std::memory_order_acquire) || fault() == AdoptFault::NoResources ||
      !mirror_enabled() ||
      !adopt_binds_ready(nullptr) || std::this_thread::get_id() != g_res_main) {
    return;
  }
  AdoptMaterialStats profile;
  const std::uint64_t t0 = g_arm_clock();
  g_arm_profile = &profile;
  g_arm_phase = &AdoptMaterialStats::arm_tag_node_map_ns;
  g_arm_since = t0;
  ++profile.arm_tag_node_map_calls;
  g_mat_tags.resolve();
  node_map_connect();
  arm_phase(&AdoptMaterialStats::arm_resolve_pending_ns);
  resolve_pending(true);
  arm_phase(&AdoptMaterialStats::arm_instance_params_ns);
  if (mat_sabotage() != AdoptMaterialSabotage::SkipParams) {
    for (std::uint64_t item : g_walk_material_items) {
      ++profile.arm_instance_items;
      adopt_instance_params(item);
    }
  }
  arm_phase(nullptr);
  profile.arm_ns = g_arm_since - t0;
  profile.arm_shader_preprocessed_ns = profile.arm_shader_get_code_ns +
      profile.arm_shader_temp_setup_ns + profile.arm_shader_temp_set_code_ns +
      profile.arm_shader_temp_get_rid_ns + profile.arm_shader_temp_free_ns +
      profile.arm_shader_adopt_ns + profile.arm_shader_defaults_ns;
  g_arm_profile = nullptr;
  mat_stat([&](AdoptMaterialStats &s) {
    s.arm_ns += profile.arm_ns;
    s.arm_tag_node_map_calls += profile.arm_tag_node_map_calls;
    for (int i = 0; i < 4; ++i) s.arm_resolve_round_ns[i] += profile.arm_resolve_round_ns[i];
    s.arm_tag_node_map_ns += profile.arm_tag_node_map_ns;
    s.arm_resolve_pending_ns += profile.arm_resolve_pending_ns;
    s.arm_shader_cached_ns += profile.arm_shader_cached_ns;
    s.arm_shader_readback_ns += profile.arm_shader_readback_ns;
    s.arm_shader_preprocessed_ns += profile.arm_shader_preprocessed_ns;
    s.arm_shader_get_code_ns += profile.arm_shader_get_code_ns;
    s.arm_shader_temp_setup_ns += profile.arm_shader_temp_setup_ns;
    s.arm_shader_temp_set_code_ns += profile.arm_shader_temp_set_code_ns;
    s.arm_shader_temp_get_rid_ns += profile.arm_shader_temp_get_rid_ns;
    s.arm_shader_temp_free_ns += profile.arm_shader_temp_free_ns;
    s.arm_shader_adopt_ns += profile.arm_shader_adopt_ns;
    s.arm_shader_defaults_ns += profile.arm_shader_defaults_ns;
    s.arm_material_params_ns += profile.arm_material_params_ns;
    s.arm_instance_params_ns += profile.arm_instance_params_ns;
    s.arm_texture_warm_ns += profile.arm_texture_warm_ns;
    s.arm_texture_queued_ns += profile.arm_texture_queued_ns;
    s.arm_texture_other_ns += profile.arm_texture_other_ns;
    s.arm_resolve_rounds += profile.arm_resolve_rounds;
    s.arm_shader_cached += profile.arm_shader_cached;
    s.arm_shader_readback += profile.arm_shader_readback;
    s.arm_shader_preprocessed += profile.arm_shader_preprocessed;
    s.arm_material_calls += profile.arm_material_calls;
    s.arm_instance_items += profile.arm_instance_items;
    s.arm_texture_warm += profile.arm_texture_warm;
    s.arm_texture_queued += profile.arm_texture_queued;
    s.arm_texture_other += profile.arm_texture_other;
    s.arm_texture_references += profile.arm_texture_references;
    s.arm_texture_in_flight += profile.arm_texture_in_flight;
    s.arm_default_textures += profile.arm_default_textures;
    s.arm_texture_in_flight_ns += profile.arm_texture_in_flight_ns;
    s.arm_default_textures_ns += profile.arm_default_textures_ns;
  });
}

bool materialize_param_texture(std::uint64_t rid, bool shader_default, TextureProof proof) {
  if (!g_arm_profile) return materialize(rid, RefKind::Texture, proof);
  // The outer phase includes known textures and proxy/CanvasTexture dispatch. Each 2D
  // dependency adopts in its own nested phase, so several channels cannot overwrite a result.
  ArmPhase phase(&AdoptMaterialStats::arm_texture_other_ns);
  ++g_arm_profile->arm_texture_references;
  const auto start = g_arm_since;
  const bool result = materialize(rid, RefKind::Texture, proof);
  if (shader_default) {
    ++g_arm_profile->arm_default_textures;
    g_arm_profile->arm_default_textures_ns += g_arm_clock() - start;
  }
  return result;
}

void adopt_materials_resolve() {
  if (!g_res_active.load(std::memory_order_acquire) || fault() == AdoptFault::NoResources ||
      !mirror_enabled() || !g_binds_resolved ||
      std::this_thread::get_id() != g_res_main) {
    return;
  }
  if (!mirror_instance().has_pending_material_refs()) {
    return;  // LAR3: nothing queued since the last drain
  }
  const std::uint64_t t0 = now_ns();
  node_map_prune();
  resolve_pending(false);
  const std::uint64_t t1 = now_ns();
  mat_stat([&](AdoptMaterialStats &s) {
    ++s.resolve_passes;
    s.resolve_ns += t1 - t0;
  });
}


// --- PM5: the particle_process_material builtin and the pre-draw pump -----------------------

namespace {

struct PpmBinds {
  bool tried = false;
  bool ok = false;
  GDExtensionMethodBindPtr get_process_material = nullptr;  // GPUParticles2D
  GDExtensionMethodBindPtr get_emission_shape = nullptr;
  GDExtensionMethodBindPtr get_particle_flag = nullptr;
  GDExtensionMethodBindPtr get_param_texture = nullptr;
  GDExtensionMethodBindPtr get_color_ramp = nullptr;
  GDExtensionMethodBindPtr get_color_initial_ramp = nullptr;
  GDExtensionMethodBindPtr get_alpha_curve = nullptr;
  GDExtensionMethodBindPtr get_emission_curve = nullptr;
  GDExtensionMethodBindPtr get_velocity_limit_curve = nullptr;
  GDExtensionMethodBindPtr get_emission_color_texture = nullptr;
  GDExtensionMethodBindPtr get_sub_emitter_mode = nullptr;
  GDExtensionMethodBindPtr is_attractor_interaction_enabled = nullptr;
  GDExtensionMethodBindPtr get_collision_mode = nullptr;
  GDExtensionMethodBindPtr is_collision_using_scale = nullptr;
  GDExtensionMethodBindPtr get_turbulence_enabled = nullptr;
  GDExtensionMethodBindPtr resource_get_rid = nullptr;
  void *tag_gpu_particles = nullptr;
  void *tag_ppm = nullptr;
  void *tag_curve_xyz = nullptr;
};
PpmBinds g_ppm;
std::mutex g_ppm_mutex;
PpmStats g_ppm_stats;
std::set<std::uint64_t> g_ppm_unresolved;  // shader RIDs counted unresolved (once each)

bool ppm_binds() {
  if (g_ppm.tried) {
    return g_ppm.ok;
  }
  g_ppm.tried = true;
  if (g_iface.object_method_bind_ptrcall == nullptr || g_iface.classdb_get_class_tag == nullptr ||
      g_iface.object_cast_to == nullptr || g_iface.ref_get_object == nullptr) {
    return false;
  }
  const char *ppm = "ParticleProcessMaterial";
  g_ppm.get_process_material = method_bind("GPUParticles2D", "get_process_material", 5934680LL);
  g_ppm.get_emission_shape = method_bind(ppm, "get_emission_shape", 3719733018LL);
  g_ppm.get_particle_flag = method_bind(ppm, "get_particle_flag", 3895316907LL);
  g_ppm.get_param_texture = method_bind(ppm, "get_param_texture", 3489372978LL);
  g_ppm.get_color_ramp = method_bind(ppm, "get_color_ramp", 3635182373LL);
  g_ppm.get_color_initial_ramp = method_bind(ppm, "get_color_initial_ramp", 3635182373LL);
  g_ppm.get_alpha_curve = method_bind(ppm, "get_alpha_curve", 3635182373LL);
  g_ppm.get_emission_curve = method_bind(ppm, "get_emission_curve", 3635182373LL);
  g_ppm.get_velocity_limit_curve = method_bind(ppm, "get_velocity_limit_curve", 3635182373LL);
  g_ppm.get_emission_color_texture = method_bind(ppm, "get_emission_color_texture", 3635182373LL);
  g_ppm.get_sub_emitter_mode = method_bind(ppm, "get_sub_emitter_mode", 2399052877LL);
  g_ppm.is_attractor_interaction_enabled =
      method_bind(ppm, "is_attractor_interaction_enabled", 36873697LL);
  g_ppm.get_collision_mode = method_bind(ppm, "get_collision_mode", 139371864LL);
  g_ppm.is_collision_using_scale = method_bind(ppm, "is_collision_using_scale", 36873697LL);
  g_ppm.get_turbulence_enabled = method_bind(ppm, "get_turbulence_enabled", 36873697LL);
  g_ppm.resource_get_rid = method_bind("Resource", "get_rid", 2944877500LL);
  g_ppm.tag_gpu_particles = Tags::tag("GPUParticles2D");
  g_ppm.tag_ppm = Tags::tag(ppm);
  g_ppm.tag_curve_xyz = Tags::tag("CurveXYZTexture");
  g_ppm.ok = g_ppm.get_process_material != nullptr && g_ppm.get_emission_shape != nullptr &&
             g_ppm.get_particle_flag != nullptr && g_ppm.get_param_texture != nullptr &&
             g_ppm.get_color_ramp != nullptr && g_ppm.get_color_initial_ramp != nullptr &&
             g_ppm.get_alpha_curve != nullptr && g_ppm.get_emission_curve != nullptr &&
             g_ppm.get_velocity_limit_curve != nullptr &&
             g_ppm.get_emission_color_texture != nullptr &&
             g_ppm.get_sub_emitter_mode != nullptr &&
             g_ppm.is_attractor_interaction_enabled != nullptr &&
             g_ppm.get_collision_mode != nullptr && g_ppm.is_collision_using_scale != nullptr &&
             g_ppm.get_turbulence_enabled != nullptr && g_ppm.resource_get_rid != nullptr &&
             g_ppm.tag_gpu_particles != nullptr && g_ppm.tag_ppm != nullptr;
  return g_ppm.ok;
}

std::int64_t ppm_int(GDExtensionMethodBindPtr bind, void *object, const std::int64_t *arg) {
  std::int64_t out = 0;
  const GDExtensionConstTypePtr args[1] = {arg};
  g_iface.object_method_bind_ptrcall(bind, object, arg != nullptr ? args : nullptr, &out);
  return out;
}

bool ppm_bool(GDExtensionMethodBindPtr bind, void *object, const std::int64_t *arg) {
  std::uint8_t out = 0;
  const GDExtensionConstTypePtr args[1] = {arg};
  g_iface.object_method_bind_ptrcall(bind, object, arg != nullptr ? args : nullptr, &out);
  return out != 0;
}

// A Ref<Texture2D> getter: whether it returns a valid texture (and, with `tag`, of that class).
bool ppm_texture(GDExtensionMethodBindPtr bind, void *object, const std::int64_t *arg,
                 void *tag = nullptr) {
  RefSlot slot;
  const GDExtensionConstTypePtr args[1] = {arg};
  g_iface.object_method_bind_ptrcall(bind, object, arg != nullptr ? args : nullptr, &slot.slot);
  void *texture = slot.object();
  return texture != nullptr && (tag == nullptr || as(texture, tag) != nullptr);
}

// ParticleProcessMaterial::_compute_key (scene/resources/particle_process_material.h:158-188).
rs2::BuiltinParticleProcessMaterial ppm_key(void *m) {
  rs2::BuiltinParticleProcessMaterial k;
  k.color_ramp = ppm_texture(g_ppm.get_color_ramp, m, nullptr);
  const std::int64_t shape = ppm_int(g_ppm.get_emission_shape, m, nullptr);
  k.emission_shape = static_cast<std::uint8_t>(shape >= 0 && shape < rs2::kPpmEmissionShapes ? shape
                                                                                              : 0);
  k.emission_color_texture =
      shape >= 4 /* EMISSION_SHAPE_POINTS */ &&
      ppm_texture(g_ppm.get_emission_color_texture, m, nullptr);
  const std::int64_t sub = ppm_int(g_ppm.get_sub_emitter_mode, m, nullptr);
  k.sub_emitter = static_cast<std::uint8_t>(sub >= 0 && sub < rs2::kPpmSubEmitterModes ? sub : 0);
  const std::int64_t collision = ppm_int(g_ppm.get_collision_mode, m, nullptr);
  k.collision = static_cast<std::uint8_t>(
      collision >= 0 && collision < rs2::kPpmCollisionModes ? collision : 0);
  k.attractor = ppm_bool(g_ppm.is_attractor_interaction_enabled, m, nullptr);
  k.collision_scale = ppm_bool(g_ppm.is_collision_using_scale, m, nullptr);
  k.turbulence = ppm_bool(g_ppm.get_turbulence_enabled, m, nullptr);
  k.velocity_limit_curve = ppm_texture(g_ppm.get_velocity_limit_curve, m, nullptr);
  k.alpha_curve = ppm_texture(g_ppm.get_alpha_curve, m, nullptr);
  k.emission_curve = ppm_texture(g_ppm.get_emission_curve, m, nullptr);
  k.color_initial_ramp = ppm_texture(g_ppm.get_color_initial_ramp, m, nullptr);
  const std::int64_t orbit = 2;  // PARAM_ORBIT_VELOCITY
  k.orbit_velocity_curve_xyz = g_ppm.tag_curve_xyz != nullptr &&
                               ppm_texture(g_ppm.get_param_texture, m, &orbit, g_ppm.tag_curve_xyz);
  for (std::int64_t i = 0; i < rs2::kPpmParamCount; ++i) {
    if (ppm_texture(g_ppm.get_param_texture, m, &i)) {
      k.textures |= 1u << i;
    }
  }
  for (std::int64_t i = 0; i < rs2::kPpmFlagCount; ++i) {
    if (ppm_bool(g_ppm.get_particle_flag, m, &i)) {
      k.particle_flags |= 1u << i;
    }
  }
  return k;
}

// The pre-draw pump's callable and flag.
alignas(8) unsigned char g_pump_callable[16] = {};
bool g_pump_made = false;
bool g_pump_connected = false;
int g_pump_userdata = 0;
std::atomic<bool> g_pump_fired{false};
std::atomic<bool> g_pump_emitting{false};
GDExtensionMethodBindPtr g_pump_connect = nullptr;
GDExtensionMethodBindPtr g_pump_disconnect = nullptr;
GDExtensionMethodBindPtr g_pump_emit = nullptr;

void pump_call(void * /*userdata*/, const GDExtensionConstVariantPtr * /*args*/,
               GDExtensionInt /*count*/, GDExtensionVariantPtr /*ret*/,
               GDExtensionCallError *error) {
  if (error != nullptr) {
    error->error = GDEXTENSION_CALL_OK;
  }
  if (!g_pump_emitting.load(std::memory_order_acquire)) {
    g_pump_fired.store(true, std::memory_order_release);  // the engine's own emission
  }
}

// LATE-PPM: a synthetic process shader's capture-reserved RID and code. An engine whose
// ParticleProcessMaterial assigns its shader outside get_rid() (MegaDot 4.5.1.m.12) names no
// shader to the duplicate, and no server getter returns a material's shader
// (Material.get_shader_rid is not bound). The particle_process_material
// builtin key, though, is readable from the material's own getters (ppm_key), so a synthetic
// `particles` shader carrying that key is adopted under a reserved RID (the top two bits set, which
// no 31-bit-validator RID takes) and re-keyed if a hooked call ever names the engine's RID. A
// builtin-driven receiver (GSW) then simulates and draws the emitter; the GL receivers still draw
// nothing (a Forward+ host's process shader is RD-only, PM7 follow-up 1), as before the fix.
// LATE-CMBT reuses the same reserved-RID synthetic shader to key a post-arm process material whose
// material_create_from_shader / material_set_shader named a pre-arm shader RID.
constexpr std::uint64_t kSyntheticPpmShader = (1ull << 63) | (1ull << 62);
// FOG-U: the synthetic code also declares the process shader's always-declared default-valued
// uniforms (the stock 4.5.1 `particle_process_material` code declares these with a default and no
// property setter ever sets them), so the shader-aware read supplies their declared defaults when
// `material_get_param` has no value. The builtin-driven receivers ignore the code (they simulate
// from the builtin key), so the extra declarations change nothing for them.
const char kPpmSyntheticCode[] =
    "shader_type particles;\n\n"
    "// Synthetic: this engine assigns the process material's shader outside get_rid().\n"
    "uniform float inherit_emitter_velocity_ratio = 0.0;\n"
    "uniform vec3 emission_shape_offset = vec3(0.0);\n"
    "uniform vec3 emission_shape_scale = vec3(1.0);\n"
    "uniform vec3 velocity_pivot = vec3(0.0);\n"
    "void process() {\n"
    "\tfloat _t = TIME;\n"
    "}\n";

std::uint64_t adopt_ppm_builtin(void *material);  // PM7, below

// LAR4: whether the shader the registry recorded for material `rid` is itself registered (a
// shader made under the hooks, which the registry adopts with its real code).
bool material_shader_registered(std::uint64_t rid) {
  if (!rs::registry_on()) {
    return false;
  }
  rs::RegistryMaterial reg;
  rs::RegistryKind kind = rs::RegistryKind::Texture2d;
  return rs::registry_material(rid, &reg) && reg.shader != 0 &&
         rs::registry_lookup(reg.shader, &kind) && kind == rs::RegistryKind::Shader;
}

}  // namespace

// LATE-RES (gap #5): at the frame boundary, after the LATE-CMBT loop. Defined after the PM7
// helpers it uses (pta_process_material, adopt_ppm).
void adopt_particles_resolve_unknown_material(
    const std::vector<Mirror::PpmUnknownMaterialCandidate> &candidates);

std::uint64_t ppm_key_bits(const rs2::BuiltinParticleProcessMaterial &k) {
  // 40 bits, each field in its own range (ppm_key clamps the enums), so two keys share a synthetic
  // RID exactly when they are equal -- materials on one key share one entry, as the engine's
  // shader_map does, and a hit never needs a key comparison.
  std::uint64_t bits = 0;
  int at = 0;
  auto put = [&bits, &at](std::uint64_t value, int width) {
    bits |= (value & ((1ull << width) - 1)) << at;
    at += width;
  };
  put(k.emission_shape, 3);                     // < kPpmEmissionShapes (7)
  put(k.particle_flags, rs2::kPpmFlagCount);    // 4
  put(k.textures, rs2::kPpmParamCount);         // 18
  put(k.color_ramp ? 1 : 0, 1);
  put(k.color_initial_ramp ? 1 : 0, 1);
  put(k.alpha_curve ? 1 : 0, 1);
  put(k.emission_curve ? 1 : 0, 1);
  put(k.velocity_limit_curve ? 1 : 0, 1);
  put(k.orbit_velocity_curve_xyz ? 1 : 0, 1);
  put(k.emission_color_texture ? 1 : 0, 1);
  put(k.sub_emitter, 3);                        // < kPpmSubEmitterModes (5)
  put(k.attractor ? 1 : 0, 1);
  put(k.collision, 2);                          // < kPpmCollisionModes (3)
  put(k.collision_scale ? 1 : 0, 1);
  put(k.turbulence ? 1 : 0, 1);
  return bits;  // at == 40: far below the two reserved top bits
}
static_assert(rs2::kPpmEmissionShapes <= 8 && rs2::kPpmSubEmitterModes <= 8 &&
                  rs2::kPpmCollisionModes <= 4 && rs2::kPpmFlagCount + rs2::kPpmParamCount <= 32,
              "ppm_key_bits: a builtin key field outgrew its width");

void adopt_particles_resolve() {
  if (!mirror_enabled()) {
    return;
  }
  Mirror &m = mirror_instance();
  // the mirror's queue replaces the ppm epoch. A
  // frame that queued nothing costs this one atomic load; otherwise only the queued emitters are
  // looked at (rs_mirror.h take_ppm_candidates).
  if (!m.has_pending_ppm() || !m.particles_options().enabled || !ppm_binds()) {
    return;
  }
  const Mirror::PpmResolveCandidates candidates = m.take_ppm_candidates();
  {
    std::lock_guard<std::mutex> lock(g_ppm_mutex);
    ++g_ppm_stats.drains;
  }
  for (const Mirror::PpmCandidate &c : candidates.builtin) {
    bool done = false;
    for (const auto &pair : c.pairs) {
      void *node = node_of(pair.second);
      if (node == nullptr || as(node, g_ppm.tag_gpu_particles) == nullptr) {
        continue;
      }
      RefSlot slot;
      g_iface.object_method_bind_ptrcall(g_ppm.get_process_material, node, nullptr, &slot.slot);
      void *material = slot.object();
      if (material == nullptr || as(material, g_ppm.tag_ppm) == nullptr) {
        continue;
      }
      std::uint64_t rid = 0;
      g_iface.object_method_bind_ptrcall(g_ppm.resource_get_rid, material, nullptr, &rid);
      if (rid != pair.first) {
        continue;
      }
      m.set_shader_ppm(c.shader_rid, ppm_key(material));
      std::lock_guard<std::mutex> lock(g_ppm_mutex);
      ++g_ppm_stats.builtin_resolved;
      g_ppm_unresolved.erase(c.shader_rid);
      done = true;
      break;
    }
    if (!done) {
      std::lock_guard<std::mutex> lock(g_ppm_mutex);
      if (g_ppm_unresolved.insert(c.shader_rid).second) {
        ++g_ppm_stats.builtin_unresolved;
      }
    }
  }
  // LATE-CMBT: a post-arm process material whose material_create_from_shader / material_set_shader
  // named a shader RID the mirror does not know is `unknown-shader`. Key it through its
  // particle_process_material builtin: adopt a synthetic `particles` shader carrying the key, then
  // re-key the material to it, so a builtin-driven receiver simulates the emitter. LAR4: only for a
  // shader older than the hooks (the residual). A registered shader is the registry's: the hook
  // sites and the material queue (adopt_materials_resolve, which runs first) adopt its real code,
  // so the material is left for them and never re-keyed to the placeholder.
  for (const auto &pair : candidates.unknown_shader) {
    if (material_shader_registered(pair.first)) {
      std::lock_guard<std::mutex> lock(g_ppm_mutex);
      ++g_ppm_stats.unknown_shader_registered;
      continue;
    }
    void *node = node_of(pair.second);
    if (node == nullptr || as(node, g_ppm.tag_gpu_particles) == nullptr) {
      continue;
    }
    RefSlot slot;
    g_iface.object_method_bind_ptrcall(g_ppm.get_process_material, node, nullptr, &slot.slot);
    void *material = slot.object();
    if (material == nullptr || as(material, g_ppm.tag_ppm) == nullptr) {
      continue;
    }
    std::uint64_t rid = 0;
    g_iface.object_method_bind_ptrcall(g_ppm.resource_get_rid, material, nullptr, &rid);
    if (rid != pair.first) {
      continue;
    }
    const std::uint64_t synth = adopt_ppm_builtin(material);
    if (synth == 0) {
      continue;  // no synthetic shader: the material stays unknown-shader
    }
    hooks_adopt_material_shader(pair.first, synth);
    std::lock_guard<std::mutex> lock(g_ppm_mutex);
    ++g_ppm_stats.unknown_shader_keyed;
  }
  // LATE-RES (gap #5): a pre-arm process material an emitter was given is `unknown-material` (its
  // material RID was never adopted). Adopt it through the node map and re-link the emitter.
  adopt_particles_resolve_unknown_material(candidates.unknown_material);
}

PpmStats adopt_particles_stats() {
  std::lock_guard<std::mutex> lock(g_ppm_mutex);
  PpmStats out = g_ppm_stats;
  // A shader counted unresolved and later keyed is resolved, not both.
  out.builtin_unresolved = g_ppm_unresolved.size();
  return out;
}

bool predraw_pump_connect(std::string *why) {
  void *rs_singleton = singleton_object("RenderingServer");
  g_pump_connect = method_bind("Object", "connect", 1518946055LL);
  g_pump_disconnect = method_bind("Object", "disconnect", 1874754934LL);
  g_pump_emit = method_bind("Object", "emit_signal", 4047867050LL);
  if (rs_singleton == nullptr || g_pump_connect == nullptr || g_pump_emit == nullptr ||
      g_iface.callable_custom_create2 == nullptr || g_iface.object_method_bind_call == nullptr ||
      g_iface.get_variant_from_type_constructor == nullptr) {
    *why = "predraw-pump-unavailable";
    return false;
  }
  if (!g_pump_made) {
    GDExtensionCallableCustomInfo2 info;
    std::memset(&info, 0, sizeof(info));
    info.callable_userdata = &g_pump_userdata;
    info.token = g_iface.library;
    info.call_func = &pump_call;
    g_iface.callable_custom_create2(g_pump_callable, &info);
    g_pump_made = true;
  }
  StringName signal("frame_pre_draw");
  const std::int64_t flags = 0;
  const GDExtensionConstTypePtr args[3] = {signal.ptr(), g_pump_callable, &flags};
  std::int64_t result = -1;
  g_iface.object_method_bind_ptrcall(g_pump_connect, rs_singleton, args, &result);
  g_pump_connected = result == 0;
  g_pump_fired.store(false);
  if (!g_pump_connected) {
    *why = "predraw-pump-connect-failed";
  }
  return g_pump_connected;
}

void predraw_pump_disconnect() {
  if (g_root_finalized) {
    g_pump_connected = false;
    return;
  }
  void *rs_singleton = singleton_object("RenderingServer");
  if (!g_pump_connected || rs_singleton == nullptr || g_pump_disconnect == nullptr) {
    return;
  }
  StringName signal("frame_pre_draw");
  const GDExtensionConstTypePtr args[2] = {signal.ptr(), g_pump_callable};
  g_iface.object_method_bind_ptrcall(g_pump_disconnect, rs_singleton, args, nullptr);
  g_pump_connected = false;
}

bool predraw_pump_frame() {
  if (!g_pump_connected) {
    return false;
  }
  if (g_pump_fired.exchange(false, std::memory_order_acq_rel)) {
    return false;  // the engine drew this iteration (RenderingServer::draw emitted it)
  }
  void *rs_singleton = singleton_object("RenderingServer");
  if (rs_singleton == nullptr) {
    return false;
  }
  StringName signal("frame_pre_draw");
  VariantSlot name;
  g_iface.get_variant_from_type_constructor(GDEXTENSION_VARIANT_TYPE_STRING_NAME)(name.data,
                                                                                  const_cast<void *>(signal.ptr()));
  const GDExtensionConstVariantPtr args[1] = {name.data};
  VariantSlot ret;
  GDExtensionCallError error;
  std::memset(&error, 0, sizeof(error));
  g_pump_emitting.store(true, std::memory_order_release);
  g_iface.object_method_bind_call(g_pump_emit, rs_singleton, args, 1, ret.data, &error);
  g_pump_emitting.store(false, std::memory_order_release);
  return error.error == GDEXTENSION_CALL_OK;
}

// --- PM7: pre-arm GPUParticles2D emitters (render-stream-12.md "As built (PM7)") --------------

namespace {

// LAR5: the emitter itself is adopted from the registry (no getter); these binds serve only the
// residual process-material reads (pta_process_material, adopt_ppm's FOG-U read-back), whose
// material comes from the drawing node.
struct PtaBinds {
  bool tried = false;
  bool ok = false;
  GDExtensionMethodBindPtr process_material = nullptr, resource_get_rid = nullptr,
                           material_get_param = nullptr;
  void *tag_gpu_particles = nullptr, *tag_ppm = nullptr, *tag_resource = nullptr;
};
PtaBinds g_pta;
std::mutex g_pta_mutex;  // the stats and the subemitter waits
EmitterAdoptStats g_pta_stats;
// LAR6: refused emitters and process materials (PM7's g_pta_refused and g_pta_refused_materials)
// are the one refused map's (Refusal::Particles, Refusal::ProcessMaterial), never retried.
// An adopted emitter whose recorded subemitter the mirror did not know yet: subemitter RID ->
// parent RID, linked when that emitter is adopted.
std::multimap<std::uint64_t, std::uint64_t> g_pta_sub_wait;

bool pta_binds() {
  if (g_pta.tried) {
    return g_pta.ok;
  }
  g_pta.tried = true;
  if (g_iface.object_method_bind_ptrcall == nullptr || g_iface.classdb_get_class_tag == nullptr ||
      g_iface.object_cast_to == nullptr || g_iface.ref_get_object == nullptr) {
    return false;
  }
  // 4.5.1's hashes (extension_api.json).
  g_pta.process_material = method_bind("GPUParticles2D", "get_process_material", 5934680LL);
  g_pta.resource_get_rid = method_bind("Resource", "get_rid", 2944877500LL);
  g_pta.material_get_param = method_bind("RenderingServer", "material_get_param", 2621281810LL);
  g_pta.tag_gpu_particles = Tags::tag("GPUParticles2D");
  g_pta.tag_ppm = Tags::tag("ParticleProcessMaterial");
  g_pta.tag_resource = Tags::tag("Resource");
  g_pta.ok = g_pta.tag_gpu_particles != nullptr && g_pta.tag_resource != nullptr &&
             g_pta.process_material != nullptr && g_pta.resource_get_rid != nullptr &&
             g_pta.material_get_param != nullptr;
  return g_pta.ok;
}

template <typename F>
void pta_stat(F f) {
  std::lock_guard<std::mutex> lock(g_pta_mutex);
  f(g_pta_stats);
}

std::uint64_t pta_rid(void *resource) {
  std::uint64_t out = 0;
  g_iface.object_method_bind_ptrcall(g_pta.resource_get_rid, resource, nullptr, &out);
  return out;
}

// Adopts (or returns) the synthetic process shader for `material`'s builtin key: a `particles`
// shader with the particle_process_material builtin, under a reserved RID. 0 when the key cannot be
// read or the shader cannot be adopted.
std::uint64_t adopt_ppm_builtin(void *material) {
  if (!ppm_binds()) {
    return 0;
  }
  const rs2::BuiltinParticleProcessMaterial key = ppm_key(material);
  const std::uint64_t synth = kSyntheticPpmShader | ppm_key_bits(key);
  Mirror &m = mirror_instance();
  if (!m.knows_shader(synth)) {
    if (!hooks_adopt_shader(synth, kPpmSyntheticCode)) {
      return 0;
    }
    m.set_shader_ppm(synth, key);
    pta_stat([](EmitterAdoptStats &s) { ++s.ppm_shaders; });
  }
  return synth;
}

// a pre-arm ParticleProcessMaterial (`material`,
// RID `rid`). PM7's duplicate trick is gone.
//   - Registered (made under the hooks): adopted from the registry, as any material (LAR3): the
//     shader material_set_shader named, with the code the server was given, and every recorded
//     parameter. No getter is read, so the dummy renderer's empty shader_get_code and NIL
//     material_get_param do not matter: a headless capture carries the real values.
//   - Older than the hooks (the residual, Q3), or registered with no recorded binding (a shader
//     older than the hooks, or registry-drop-binding): LATE-PPM's placeholder, a synthetic
//     `particles` shader carrying the material's particle_process_material builtin key (M17),
//     with the recorded parameters when registered and, when not, the placeholder's declared
//     uniforms (FOG-U: read back, or their declared default). Nothing else names the residual's
//     parameters without the duplicate; F1 retired load-late as a fidelity target.
// False: unknown-material stays.
// The registered branch of adopt_ppm, by RID alone (LAR5: an emitter adopted from the registry, and
// particles_set_process_material's reference site, have no material object): a registered process
// material with a recorded shader the registry can materialize, adopted as any material (LAR3).
// `*tried`: it was registered with such a shader (false: the caller falls to the residual).
bool adopt_ppm_registered(std::uint64_t rid, const rs::RegistryMaterial &reg, bool *tried) {
  *tried = false;
  if (reg.shader == 0 || !materialize_shader(reg.shader)) {
    return false;
  }
  *tried = true;
  if (!adopt_material_registered(rid, reg, false)) {
    pta_stat([](EmitterAdoptStats &s) { ++s.ppm_refused_material; });
    return false;
  }
  const std::uint32_t count = static_cast<std::uint32_t>(reg.params.size());
  pta_stat([count](EmitterAdoptStats &s) {
    ++s.ppm_materials;
    ++s.ppm_registry;
    s.ppm_params += count;
  });
  return true;
}

bool adopt_ppm(void *material, std::uint64_t rid) {
  Mirror &m = mirror_instance();
  rs::RegistryMaterial reg;
  const bool registered = rs::registry_on() && rs::registry_material(rid, &reg);
  if (registered) {
    bool tried = false;
    const bool adopted = adopt_ppm_registered(rid, reg, &tried);
    if (tried) {
      return adopted;
    }
  }
  // The residual: no shader the mirror can name.
  pta_stat([](EmitterAdoptStats &s) { ++s.ppm_refused_no_shader; });
  const std::uint64_t shader = adopt_ppm_builtin(material);
  if (shader == 0) {
    return false;  // the builtin key could not be read
  }
  pta_stat([](EmitterAdoptStats &s) { ++s.ppm_builtin; });
  std::vector<std::unique_ptr<VariantSlot>> values;
  std::vector<AdoptParam> params;
  std::set<std::string> seen;
  if (registered) {
    for (const rs::RegistryParam &p : reg.params) {
      if (seen.insert(p.name.str()).second) params.push_back({p.name.str(), p.value.get()});
    }
  }
  // FOG-U: the placeholder's declared uniforms no setter ever set, read back from the server when
  // it keeps a value (GLES3), else their declared default (the dummy).
  std::string code;
  void *rs_singleton = singleton_object("RenderingServer");
  if (m.shader_code_of(shader, &code)) {
    for (const UniformDecl &u : scan_uniforms(code)) {
      if (!seen.insert(u.name).second) continue;
      auto v = std::make_unique<VariantSlot>();
      if (!registered && rs_singleton != nullptr) {
        StringName sn(u.name.c_str());
        const GDExtensionConstTypePtr a2[2] = {&rid, sn.ptr()};
        g_iface.object_method_bind_ptrcall(g_pta.material_get_param, rs_singleton, a2, v->data);
      }
      if (v->type() == GDEXTENSION_VARIANT_TYPE_NIL) {
        v = uniform_default_variant(u);
        if (v == nullptr) continue;
      }
      params.push_back({u.name, v->data});
      values.push_back(std::move(v));
    }
  }
  if (!hooks_adopt_material(rid, shader, params)) {
    if (!m.knows_material(rid)) pta_stat([](EmitterAdoptStats &s) { ++s.ppm_refused_material; });
    return m.knows_material(rid);
  }
  const std::uint32_t count = static_cast<std::uint32_t>(params.size());
  pta_stat([count](EmitterAdoptStats &s) {
    ++s.ppm_materials;
    s.ppm_params += count;
  });
  return true;
}

// The process material of `node`: its RID, adopted first when the mirror does not know it.
std::uint64_t pta_process_material(void *node) {
  RefSlot slot;
  g_iface.object_method_bind_ptrcall(g_pta.process_material, node, nullptr, &slot.slot);
  void *material = slot.object();
  if (material == nullptr) {
    return 0;
  }
  const std::uint64_t rid = pta_rid(material);
  Mirror &m = mirror_instance();
  if (rid == 0 || m.knows_material(rid)) {
    return rid;
  }
  if (is_refused(rid)) {
    return rid;  // refused before: still unknown-material, not read again
  }
  bool adopted = false;
  if (g_pta.tag_ppm != nullptr && as(material, g_pta.tag_ppm) != nullptr) {
    adopted = adopt_ppm(material, rid);
  } else {
    if (g_mat_tags.resource == nullptr) g_mat_tags.resolve();
    adopted = adopt_material_object(material, rid, false);
    if (adopted) pta_stat([](EmitterAdoptStats &s) { ++s.other_materials; });
  }
  if (!adopted && refuse(rid, Refusal::ProcessMaterial)) {
    std::lock_guard<std::mutex> lock(g_pta_mutex);
    ++g_pta_stats.ppm_refused;
  }
  return rid;  // an unknown one makes the entry unknown-material, as a hooked call would
}

// the adoption entry of a registered emitter, built from
// the registry's record alone: the configuration and floats as the engine's setters declared them,
// the trail poses the last particles_set_trail_bind_poses gave, the recorded draw passes, process
// material and subemitter. PM7's node getters, its collision-size and transform-align inferences
// and its thread-local draw note are gone.
Mirror::ParticlesAdopt pta_config(const rs::RegistryParticles &r) {
  Mirror::ParticlesAdopt a;
  a.mode_2d = r.mode_2d;
  a.emitting = r.emitting;
  a.one_shot = r.one_shot;
  a.interpolate = r.interpolate;
  a.fractional_delta = r.fractional_delta;
  a.local = r.local;
  a.trails = r.trails;
  a.amount = r.amount;
  a.fixed_fps = r.fixed_fps;
  a.draw_order = r.draw_order;
  a.transform_align = r.transform_align;
  a.seed = r.seed;
  a.material = r.process_material;
  a.passes = r.passes;
  a.floats.assign(r.floats.begin(), r.floats.end());
  a.floats.insert(a.floats.end(), r.poses.begin(), r.poses.end());
  return a;
}

}  // namespace

namespace {

// materialize()'s RefKind::ProcessMaterial (LAR5's reference site), any thread: registry-only.
bool ref_process_material(std::uint64_t rid) {
  if (t_res_inside || fault() == AdoptFault::NoParticles || !rs::registry_on()) {
    return false;
  }
  Mirror &m = mirror_instance();
  if (!m.particles_options().enabled || m.knows_material(rid) || is_refused(rid)) {
    return false;
  }
  rs::RegistryMaterial reg;
  if (!rs::registry_material(rid, &reg)) {
    return false;  // older than the hooks: the LATE-RES re-link reads it from the node
  }
  // A lean binding needs renderer getters even when its shared shader is already known.
  // Leave it unrefused so materialize queues the reference for the main-thread drain.
  if (reg.readback && !g_res_dummy_host.load(std::memory_order_relaxed) &&
      std::this_thread::get_id() != g_res_main) return false;
  bool tried = false;
  const bool adopted = adopt_ppm_registered(rid, reg, &tried);
  if (tried && !adopted && refuse(rid, Refusal::ProcessMaterial)) {
    std::lock_guard<std::mutex> lock(g_pta_mutex);
    ++g_pta_stats.ppm_refused;
  }
  return adopted;
}

// materialize()'s RefKind::Particles on the main thread (its gates, the known check, the refused
// map and the off-main queue are materialize's).
void ref_particles(std::uint64_t particles) {
  Mirror &m = mirror_instance();
  const std::uint64_t t0 = now_ns();
  rs::RegistryParticles rec;
  if (!rs::registry_on() || !rs::registry_particles(particles, &rec)) {
    // F1: an emitter older than the hooks (or past the family's cap) has no record, and RS has no
    // particles getter: a typed refusal, `preload-particles`; its draws stay unknown-particles.
    if (refuse(particles, Refusal::Particles)) {
      std::lock_guard<std::mutex> lock(g_pta_mutex);
      ++g_pta_stats.refused;
      ++g_pta_stats.refused_preload_particles;
    }
    return;
  }
  // Dependencies first (design R4): the draw-pass meshes (G8r's read-back; the mesh family keeps
  // its getter) and a registered process material. A process material the registry cannot supply
  // (older than the hooks, or with no recorded binding) leaves the entry unknown-material, and the
  // mirror queues it for adopt_particles_resolve's LATE-RES re-link (M17's placeholder, the
  // residual).
  std::uint32_t meshes = 0;
  for (std::uint64_t mesh : rec.passes) {
    if (mesh == 0 || m.knows_mesh(mesh)) continue;
    materialize(mesh, RefKind::Mesh);
    if (m.knows_mesh(mesh)) ++meshes;
  }
  if (rec.process_material != 0) {
    materialize(rec.process_material, RefKind::ProcessMaterial);
  }
  void *server = nullptr;
  const GDExtensionConstTypePtr args[] = {&particles};
  if (rec.restart_on_adopt && !g_res_dummy_host.load(std::memory_order_relaxed)) {
    server = singleton_object("RenderingServer");
    if (server == nullptr) return;
    // A completed one-shot must stay completed: the server may have stopped it internally.
    ptrcall(kRsParticlesGetEmitting, server, args, &rec.emitting);
  }
  Mirror::ParticlesAdopt a = pta_config(rec);
  bool waits = false;
  if (rec.subemitter != 0 && rec.subemitter != particles) {
    if (m.knows_particles(rec.subemitter)) {
      a.subemitter = rec.subemitter;
    } else {
      waits = true;  // linked when that emitter is adopted
    }
  }
  if (!hooks_adopt_particles(particles, a)) {
    return;
  }
  std::vector<std::uint64_t> parents;
  {
    std::lock_guard<std::mutex> lock(g_pta_mutex);
    if (waits) g_pta_sub_wait.emplace(rec.subemitter, particles);
    const auto range = g_pta_sub_wait.equal_range(particles);
    for (auto it = range.first; it != range.second; ++it) parents.push_back(it->second);
    g_pta_sub_wait.erase(range.first, range.second);
    ++g_pta_stats.emitters;
    g_pta_stats.meshes += meshes;
    if (a.subemitter != 0) ++g_pta_stats.subemitters;
  }
  for (std::uint64_t parent : parents) {
    if (m.knows_particles(parent)) {
      hooks_adopt_particles_subemitter(parent, particles);
      pta_stat([](EmitterAdoptStats &s) { ++s.subemitters; });
    }
  }
  // Adopt even a subemitter with no draw of its own. The parent is already known, so a cycle
  // terminates at that known RID; the wait above links it before either restart is published.
  if (waits) materialize(rec.subemitter, RefKind::Particles);
  // Restart only after the dependency graph is installed. Reading emitting above keeps a
  // completed one-shot stopped, even though its last observed setter still said true.
  if (server != nullptr && rec.emitting) ptrcall(kRsParticlesRestart, server, args, nullptr);
  pta_stat([t0](EmitterAdoptStats &s) { s.adopt_ns += now_ns() - t0; });
}

}  // namespace

void adopt_emitters_reset() {
  std::lock_guard<std::mutex> lock(g_pta_mutex);
  g_pta_stats = EmitterAdoptStats();
  g_pta_sub_wait.clear();  // LAR6: the refusals are the refused map's (adopt_resources_begin)
}

void adopt_emitters_forget(std::uint64_t rid) {
  std::lock_guard<std::mutex> lock(g_pta_mutex);
  g_pta_sub_wait.erase(rid);  // LAR6: the refusal goes with adopt_resource_freed's erase
}

// --- LAR6: the one entry, the off-main queue and the frame drain ------------------------------
//

namespace {

bool knows(Mirror &m, RefKind ref, std::uint64_t rid) {
  switch (ref) {
  case RefKind::Texture: return m.knows_texture(rid);
  case RefKind::Mesh: return m.knows_mesh(rid);
  case RefKind::Multimesh: return m.knows_multimesh(rid);
  case RefKind::Particles: return m.knows_particles(rid);
  case RefKind::Shader: return m.knows_shader(rid);
  case RefKind::Material:
  case RefKind::ProcessMaterial: return m.knows_material(rid);
  }
  return false;
}

}  // namespace

bool materialize_texture_replace_source(std::uint64_t rid) {
  bool staged = false;
  {
    std::lock_guard<std::mutex> lock(g_stage_mutex);
    staged = g_stage_on;
    if (staged) {
      g_stage_pending.erase(rid);
      g_stage_queue.erase(std::remove(g_stage_queue.begin(), g_stage_queue.end(), rid),
                          g_stage_queue.end());
    }
  }
  if (!staged) return materialize(rid, RefKind::Texture);
  struct RestoreCurrent {
    std::uint64_t previous = g_stage_current;
    ~RestoreCurrent() { g_stage_current = previous; }
  } restore;
  g_stage_current = rid;
  const bool adopted = materialize(rid, RefKind::Texture);
  if (!stage_pending(rid)) mirror_instance().texture_stage_finished(rid);
  return adopted;
}

bool materialize(std::uint64_t rid, RefKind ref, TextureProof proof, std::uint64_t item) {
  // Admission precedes all per-arm flags; a standby invocation keeps that view when nested.
  if (rid == 0) {
    return false;
  }
  OffmainGuard inflight;
  if (inflight.standby()) return false;
  if (!g_res_active.load(std::memory_order_seq_cst)) return false;
  if (fault() == AdoptFault::NoResources || !mirror_enabled()) {
    return false;
  }
  std::unique_lock<std::mutex> test_reader;
  if (inflight.counted() && !hooks_test_inflight_delay(&test_reader)) return false;
  Mirror &m = mirror_instance();
  switch (ref) {
  case RefKind::Shader:
    if (materialize_shader(rid)) return true;
    if (std::this_thread::get_id() != g_res_main) queue_offmain(rid, ref);
    return false;
  case RefKind::Material:
    if (materialize_material(rid, false)) return true;
    if (std::this_thread::get_id() != g_res_main) queue_offmain(rid, ref);
    return false;
  case RefKind::ProcessMaterial:
    if (ref_process_material(rid)) return true;
    if (std::this_thread::get_id() != g_res_main) queue_offmain(rid, ref);
    return false;
  case RefKind::Texture:
  case RefKind::Mesh:
  case RefKind::Multimesh:
  case RefKind::Particles:
    break;
  }
  // The getter kinds. A multimesh's adoption calls no hooked method, so it needs no re-entry guard
  // (and must leave it clear for its mesh's read-back); the others are skipped inside an adoption.
  if (ref != RefKind::Multimesh && t_res_inside) {
    return false;
  }
  if (ref == RefKind::Particles &&
      (fault() == AdoptFault::NoParticles || !m.particles_options().enabled)) {
    return false;
  }
  if (knows(m, ref, rid)) {
    return true;
  }
  if (is_refused(rid)) {
    return false;  // refused once this stream: never read back again
  }
  // Only cold, admitted references need proof. Known textures and RD retain their fast paths.
  const bool gl = ref == RefKind::Texture && gl_texture_readback();
  if (gl) remember_texture_proof(rid, proof);
  if (gl && item != 0 && proof == TextureProof::Unknown) remember_draw_item(rid, item);
  if (std::this_thread::get_id() != g_res_main) {
    queue_offmain(rid, ref);  // design R4: drained at the frame boundary, on the main thread
    return false;
  }
  switch (ref) {
  case RefKind::Texture: ref_texture(rid, proof); break;
  case RefKind::Mesh: ref_mesh(rid); break;
  case RefKind::Multimesh: adopt_multimesh_locked_out(rid); break;
  case RefKind::Particles: ref_particles(rid); break;
  default: break;
  }
  return knows(m, ref, rid);
}

namespace {

// The off-main queue's drain (main thread, frame boundary). Each live entry is materialized as its
// reference would have been on the main thread; one freed while queued is skipped.
void drain_offmain() {
  if (!g_queue_nonempty.load(std::memory_order_acquire)) {
    return;
  }
  std::vector<std::pair<std::uint64_t, RefKind>> queue;
  RidMap<std::uint8_t> queued;
  {
    std::lock_guard<std::mutex> lock(g_queue_mutex);
    queue.swap(g_queue);
    std::swap(queued, g_queued);
    g_queue_nonempty.store(false, std::memory_order_release);
  }
  if (fault() == AdoptFault::RegistryQueueDrop) {
    std::lock_guard<std::mutex> lock(g_res_mutex);  // the sabotage: every queued reference lost
    g_res_stats.offmain_dropped += static_cast<std::uint32_t>(queue.size());
    return;
  }
  Mirror &m = mirror_instance();
  std::uint32_t drained = 0;
  std::uint32_t adopted = 0;
  for (const auto &entry : queue) {
    const auto it = queued.find(entry.first);
    if (it == queued.end() || it->second == 0) {
      continue;  // freed while queued (counted dropped by adopt_resource_freed)
    }
    ++drained;
    if (materialize(entry.first, entry.second) || knows(m, entry.second, entry.first)) {
      ++adopted;
    }
  }
  std::lock_guard<std::mutex> lock(g_res_mutex);
  g_res_stats.offmain_drained += drained;
  g_res_stats.offmain_adopted += adopted;
}

}  // namespace

namespace {
std::optional<std::uint64_t> drain_census_first() {
  if (!g_census_wanted.load(std::memory_order_relaxed)) return std::nullopt;
  std::uint64_t budget = 0;
  {
    std::lock_guard<std::mutex> lock(g_stage_mutex);
    if (!g_stage_on) return std::nullopt;
    budget = g_stage_stats.budget_us;
  }
  const auto start = stage_now();
  adopt_census_step(start + budget * 1000, g_stage_clock);
  return start;
}

void drain_staged_textures(std::optional<std::uint64_t> census_start) {
  std::uint64_t budget = 0;
  {
    std::lock_guard<std::mutex> lock(g_stage_mutex);
    if (!g_stage_on) return;
    if (g_stage_first_drain) g_stage_stats.queue_at_arm = g_stage_pending.size();
    g_stage_first_drain = false;
    if (g_stage_queue.empty() && !census_start) return;
    budget = g_stage_stats.budget_us;
    ++g_stage_stats.frames_to_drain;
  }
  const auto start = census_start ? *census_start : stage_now();
  auto end = stage_now();
  const auto deadline = start + budget * 1000;
  std::size_t attempts = 0;
  {
    std::lock_guard<std::mutex> lock(g_stage_mutex);
    attempts = g_stage_queue.size();
  }
  // Census and texture work share one deadline; do not force a texture after a full slice.
  bool first = true;
  while (attempts-- && (end < deadline || (!census_start && first))) {
    first = false;
    std::uint64_t rid = 0;
    {
      std::lock_guard<std::mutex> lock(g_stage_mutex);
      if (!g_stage_on || g_stage_queue.empty()) break;
      rid = g_stage_queue.front();
      g_stage_queue.pop_front();
      if (g_stage_pending.erase(rid) == 0) continue;  // freed while queued
    }
    const auto before = stage_now();
    g_stage_current = rid;
    ref_texture(rid);
    g_stage_current = 0;
    if (!stage_pending(rid)) mirror_instance().texture_stage_finished(rid);
    end = stage_now();
    {
      std::lock_guard<std::mutex> lock(g_stage_mutex);
      g_stage_stats.max_texture_us = std::max(g_stage_stats.max_texture_us, (end - before) / 1000);
    }
  }  // A texture may exceed the remaining budget, as before.
  std::lock_guard<std::mutex> lock(g_stage_mutex);
  g_stage_stats.max_frame_us = std::max(g_stage_stats.max_frame_us, (end - start) / 1000);
}
}  // namespace

void adopt_frame_drain() {
  std::optional<std::uint64_t> census_start;
  if (adopt_resources_active() && mirror_enabled() && std::this_thread::get_id() == g_res_main)
    census_start = drain_census_first();
  // Gated as the drains always were: lazy adoption active (entry.cpp calls this only for a
  // GRC_ADOPT=arm stream while armed).
  if (g_res_active.load(std::memory_order_acquire) && fault() != AdoptFault::NoResources &&
      mirror_enabled() && std::this_thread::get_id() == g_res_main) {
    drain_offmain();
  }
  adopt_materials_resolve();  // LAR3's material queue
  if (adopt_resources_active() && mirror_enabled() && std::this_thread::get_id() == g_res_main)
    drain_staged_textures(census_start);
  // Recovered particle draws must be visible to process-material keying before publication.
  adopt_particles_resolve();  // LAR4's process-material queue
}

std::uint64_t adopt_resolve_scans() {
  const Mirror &m = mirror_instance();
  return m.material_refs_scans() + m.ppm_scans();
}

EmitterAdoptStats adopt_emitter_stats() {
  std::lock_guard<std::mutex> lock(g_pta_mutex);
  return g_pta_stats;
}

// LATE-RES (gap #5): an emitter whose process material is `unknown-material` (a pre-arm
// ParticleProcessMaterial a post-arm emitter was given). Adopt the material from the node (its
// getters, as adopt_ppm does) and re-link the emitter's process material (SetProcessMaterial now
// sees the adopted RID), so a builtin-driven receiver simulates the emitter. Defined here, after
// the PM7 helpers (pta_process_material, adopt_ppm) it uses.
void adopt_particles_resolve_unknown_material(
    const std::vector<Mirror::PpmUnknownMaterialCandidate> &candidates) {
  // pta_process_material reads through the PM7 binds, which only adopt_particles_ref resolved
  // before: a post-arm emitter given a pre-arm process material, with no pre-arm emitter adopted
  // yet, would otherwise call the engine through a null method bind.
  if (candidates.empty() || !pta_binds()) {
    return;
  }
  Mirror &m = mirror_instance();
  for (const Mirror::PpmUnknownMaterialCandidate &c : candidates) {
    void *node = node_of(c.item);
    if (node == nullptr || as(node, g_ppm.tag_gpu_particles) == nullptr) {
      continue;
    }
    const std::uint64_t rid = pta_process_material(node);
    if (rid == 0 || !m.knows_material(rid)) {
      continue;  // nothing adoptable: the emitter stays unknown-material
    }
    Mirror::ParticlesArgs a;
    a.rid = rid;
    m.particles_call(c.particles, Mirror::ParticlesOp::SetProcessMaterial, a, hooks_current_frame());
    std::lock_guard<std::mutex> lock(g_ppm_mutex);
    ++g_ppm_stats.unknown_material_keyed;
  }
}

// ===================================================================== TAG1: item identity
//
// The node map's second user, and what one item's node
// says about itself. Main thread only (ObjectDB), in the frame callback.

namespace {

IdentityQuery g_tag_query;
std::vector<std::unique_ptr<StringName>> g_tag_group_names;
std::vector<std::unique_ptr<StringName>> g_tag_meta_names;
std::unordered_map<std::uint64_t, Identity> g_tag_early;  // meta-before-ready

// ID3 (ID-D3): a CanvasItem node's mouse_filter value -- get_mouse_filter_with_override() (raw
// get_mouse_filter() under the sabotage raw-filter), plus kHasPointBit when `read_has_point` and
// the node's script implements _has_point (else `*has_point` as given) -- or -1 when the node is
// not a Control.
std::int32_t control_filter(void *node, bool read_has_point, bool raw, bool *has_point) {
  void *control = as(node, g_mat_tags.control);
  if (control == nullptr) {
    return -1;
  }
  const std::int32_t filter = static_cast<std::int32_t>(
      get_int(raw ? kControlGetMouseFilter : kControlGetMouseFilterWithOverride, control));
  if (read_has_point) {
    static StringName *const has_point_name = new StringName("_has_point");  // never destroyed
    const GDExtensionConstTypePtr args[1] = {has_point_name->ptr()};
    std::uint8_t has = 0;
    ptrcall(kObjectHasMethod, control, args, &has);
    *has_point = has != 0;
  }
  return filter + (*has_point ? item_meta::kHasPointBit : 0);
}

void fill_map(void *node, void *canvas_item_tag) {
  void *item = as(node, canvas_item_tag);
  if (item != nullptr) {
    const std::uint64_t rid = get_rid(kItemGetCanvasItem, item);
    if (rid != 0) {
      g_item_nodes[rid] = static_cast<std::uint64_t>(get_int(kObjectGetInstanceId, item));
    }
  }
  const std::int64_t count = child_count(node);
  for (std::int64_t i = 0; i < count; ++i) {
    void *child = child_at(node, i);
    if (child != nullptr) {
      fill_map(child, canvas_item_tag);
    }
  }
}

std::string string_from(GDExtensionVariantType from, int ctor_index, const void *value) {
  alignas(8) unsigned char text[8] = {};
  const GDExtensionPtrConstructor ctor =
      g_iface.variant_get_ptr_constructor(GDEXTENSION_VARIANT_TYPE_STRING, ctor_index);
  if (ctor == nullptr) {
    return std::string();
  }
  const GDExtensionConstTypePtr args[1] = {value};
  ctor(text, args);
  std::string out = utf8_of(text);
  g_iface.variant_get_ptr_destructor(GDEXTENSION_VARIANT_TYPE_STRING)(text);
  (void)from;
  return out;
}

// A meta value: a String or StringName as itself, an int as its decimal string, else null.
bool meta_text(VariantSlot &v, std::string *out) {
  switch (v.type()) {
    case GDEXTENSION_VARIANT_TYPE_STRING: {
      alignas(8) unsigned char text[8] = {};
      g_iface.get_variant_to_type_constructor(GDEXTENSION_VARIANT_TYPE_STRING)(text, v.data);
      *out = utf8_of(text);
      g_iface.variant_get_ptr_destructor(GDEXTENSION_VARIANT_TYPE_STRING)(text);
      return true;
    }
    case GDEXTENSION_VARIANT_TYPE_STRING_NAME: {
      alignas(8) unsigned char name[8] = {};
      g_iface.get_variant_to_type_constructor(GDEXTENSION_VARIANT_TYPE_STRING_NAME)(name, v.data);
      *out = string_from(GDEXTENSION_VARIANT_TYPE_STRING_NAME, 2, name);  // String(StringName)
      g_iface.variant_get_ptr_destructor(GDEXTENSION_VARIANT_TYPE_STRING_NAME)(name);
      return true;
    }
    case GDEXTENSION_VARIANT_TYPE_INT: {
      std::int64_t value = 0;
      g_iface.get_variant_to_type_constructor(GDEXTENSION_VARIANT_TYPE_INT)(&value, v.data);
      *out = std::to_string(value);
      return true;
    }
    default:
      return false;
  }
}

void resolve_node(void *node, Identity *out) {
  const IdentityQuery &q = g_tag_query;
  out->node = true;
  if ((q.fields & 1u) != 0) {  // class: Object.get_class
    out->field[0] = string_of(kObjectGetClass, node);
    out->has[0] = true;
  }
  if ((q.fields & 2u) != 0) {  // script: the attached script's resource path
    VariantSlot script;
    ptrcall(kObjectGetScript, node, nullptr, script.data);
    if (script.type() == GDEXTENSION_VARIANT_TYPE_OBJECT) {
      void *object = nullptr;
      g_iface.get_variant_to_type_constructor(GDEXTENSION_VARIANT_TYPE_OBJECT)(&object,
                                                                               script.data);
      if (object != nullptr) {
        out->field[1] = string_of(kResourceGetPath, object);
        out->has[1] = !out->field[1].empty();
      }
    }
  }
  if ((q.fields & (4u | 8u)) != 0) {
    // The instance root: the node itself when it has a scene file, else its owner.
    void *root = node;
    std::string scene = string_of(kNodeGetSceneFilePath, node);
    if (scene.empty()) {
      root = get_object(kNodeGetOwner, node);
      scene = root != nullptr ? string_of(kNodeGetSceneFilePath, root) : std::string();
    }
    if ((q.fields & 4u) != 0 && !scene.empty()) {
      out->field[2] = scene;
      out->has[2] = true;
    }
    if ((q.fields & 8u) != 0 && root != nullptr) {
      Builtin path(GDEXTENSION_VARIANT_TYPE_NODE_PATH);
      const std::uint8_t unique = 0;
      const GDExtensionConstTypePtr args[2] = {&node, &unique};
      ptrcall(kNodeGetPathTo, root, args, path.ptr());
      out->field[3] = string_from(GDEXTENSION_VARIANT_TYPE_NODE_PATH, 3, path.ptr());
      out->has[3] = true;
    }
  }
  if ((q.fields & item_meta::kV2Fields) != 0) {
    out->node_id = static_cast<std::uint64_t>(get_int(kObjectGetInstanceId, node));
  }
  if ((q.fields & item_meta::kInstanceId) != 0) {
    // ID3 (ID-D6): the node's own ObjectID. Sabotage instance-of-root: the instance root's.
    out->instance_id = out->node_id;
    if (q.instance_of_root && string_of(kNodeGetSceneFilePath, node).empty()) {
      void *owner = get_object(kNodeGetOwner, node);
      if (owner != nullptr) {
        out->instance_id = static_cast<std::uint64_t>(get_int(kObjectGetInstanceId, owner));
      }
    }
  }
  if ((q.fields & item_meta::kMouseFilter) != 0) {
    bool has_point = false;
    out->mouse_filter = control_filter(node, true, q.raw_filter, &has_point);
  }
  out->in_group.assign(g_tag_group_names.size(), false);
  for (std::size_t i = 0; i < g_tag_group_names.size(); ++i) {
    const GDExtensionConstTypePtr args[1] = {g_tag_group_names[i]->ptr()};
    std::uint8_t in = 0;
    ptrcall(kNodeIsInGroup, node, args, &in);
    out->in_group[i] = in != 0;
  }
  out->meta.assign(g_tag_meta_names.size(), {false, std::string()});
  for (std::size_t i = 0; i < g_tag_meta_names.size(); ++i) {
    const GDExtensionConstTypePtr has_args[1] = {g_tag_meta_names[i]->ptr()};
    std::uint8_t has = 0;
    ptrcall(kObjectHasMeta, node, has_args, &has);
    if (has == 0) {
      continue;  // get_meta without a default would print an error
    }
    VariantSlot fallback;
    VariantSlot value;
    const GDExtensionConstTypePtr args[2] = {g_tag_meta_names[i]->ptr(), fallback.data};
    ptrcall(kObjectGetMeta, node, args, value.data);
    out->meta[i].first = meta_text(value, &out->meta[i].second);
  }
}

void tag_resolve_early(std::uint64_t rid) {
  void *node = node_of(rid);
  if (node != nullptr) {
    Identity identity;
    resolve_node(node, &identity);
    g_tag_early[rid] = std::move(identity);
  }
}

}  // namespace

bool node_map_acquire_tag(std::string *error) {
  if (!adopt_binds_ready(error)) {
    return false;
  }
  if (g_tag_active.load(std::memory_order_seq_cst)) {
    return true;
  }
  g_mat_tags.resolve();
  void *tree = scene_tree();
  void *root = tree != nullptr ? get_object(kSceneTreeGetRoot, tree) : nullptr;
  if (root == nullptr) {
    if (error != nullptr) {
      *error = "no SceneTree root";
    }
    return false;
  }
  g_tag_active.store(true, std::memory_order_seq_cst);
  node_map_connect();
  {
    // §2.6 "Late join": the arm walker's visit fills the map before the first resolution.
    std::lock_guard<std::mutex> lock(g_node_mutex);
    fill_map(root, g_mat_tags.canvas_item);
  }
  return true;
}

void node_map_release_tag() {
  if (!g_tag_active.load(std::memory_order_seq_cst)) {
    return;
  }
  g_tag_active.store(false, std::memory_order_seq_cst);
  {
    std::lock_guard<std::mutex> lock(g_node_mutex);
    g_tag_entered.clear();
  }
  g_tag_early.clear();
  if (!g_res_active.load(std::memory_order_acquire) &&
      !g_vp_live.load(std::memory_order_acquire)) {  // VS2: the node route still needs the map
    node_map_disconnect_now();
    std::lock_guard<std::mutex> lock(g_node_mutex);
    g_item_nodes.clear();
    g_tag_entered.clear();
  }
}

void tag_set_no_reentry(bool sabotage) { g_tag_no_reentry = sabotage; }

void tag_take_entered(std::unordered_set<std::uint64_t> *out) {
  out->clear();
  std::lock_guard<std::mutex> lock(g_node_mutex);
  out->swap(g_tag_entered);
}

void tag_set_query(const IdentityQuery &query, bool before_ready) {
  g_tag_before_ready = before_ready;
  g_tag_query = query;
  g_tag_group_names.clear();
  for (const std::string &name : query.groups) {
    g_tag_group_names.push_back(std::make_unique<StringName>(name.c_str()));
  }
  g_tag_meta_names.clear();
  for (const std::string &name : query.meta_keys) {
    g_tag_meta_names.push_back(std::make_unique<StringName>(name.c_str()));
  }
  g_tag_early.clear();
}

bool item_identity(std::uint64_t rid, Identity *out, bool reentry) {
  if (g_tag_before_ready) {
    const auto early = g_tag_early.find(rid);
    if (early != g_tag_early.end()) {
      *out = std::move(early->second);
      g_tag_early.erase(early);
      return true;
    }
  }
  void *node = node_of(rid);
  if (node == nullptr) {
    return false;
  }
  if (reentry) {
    std::uint8_t inside = 0;
    ptrcall(kNodeIsInsideTree, node, nullptr, &inside);
    if (inside == 0) {
      return false;  // detached again while still alive: preserve the held identity
    }
  }
  resolve_node(node, out);
  return true;
}

void tag_prune_map() { node_map_prune(); }

// ===================================================================== ID3: the mouse_filter watch

namespace {

struct FilterWatch {
  std::uint64_t rid = 0;
  alignas(8) unsigned char callable[16] = {};  // a Callable (CallableCustom, userdata = the RID)
};
std::unordered_map<std::uint64_t, FilterWatch> g_filter_watches;  // by instance id
std::mutex g_filter_mutex;                                          // guards the two below
std::vector<std::uint64_t> g_filter_changed;
std::unordered_set<std::uint64_t> g_filter_queued;
std::atomic<bool> g_filter_on{false};
std::atomic<std::uint64_t> g_filter_calls_off{0};

void filter_changed_call(void *userdata, const GDExtensionConstVariantPtr * /*args*/,
                         GDExtensionInt /*count*/, GDExtensionVariantPtr /*ret*/,
                         GDExtensionCallError *error) {
  if (error != nullptr) {
    error->error = GDEXTENSION_CALL_OK;
  }
  if (!g_filter_on.load(std::memory_order_acquire)) {
    g_filter_calls_off.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  const std::uint64_t rid = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(userdata));
  std::lock_guard<std::mutex> lock(g_filter_mutex);
  if (g_filter_queued.insert(rid).second) {
    g_filter_changed.push_back(rid);
  }
}

void destroy_callable(unsigned char *callable) {
  g_iface.variant_get_ptr_destructor(GDEXTENSION_VARIANT_TYPE_CALLABLE)(callable);
}

StringName &property_list_changed_name() {
  static StringName *const name = new StringName("property_list_changed");  // never destroyed
  return *name;
}

}  // namespace

bool filter_watch(std::uint64_t instance_id, std::uint64_t rid) {
  if (g_filter_watches.find(instance_id) != g_filter_watches.end()) {
    return true;
  }
  void *node = as(g_iface.object_get_instance_from_id(instance_id), g_mat_tags.control);
  if (node == nullptr) {
    return false;
  }
  FilterWatch watch;
  watch.rid = rid;
  GDExtensionCallableCustomInfo2 info;
  std::memset(&info, 0, sizeof(info));
  info.callable_userdata = reinterpret_cast<void *>(static_cast<std::uintptr_t>(rid));
  info.token = g_iface.library;
  info.call_func = &filter_changed_call;
  g_iface.callable_custom_create2(watch.callable, &info);
  const std::int64_t flags = 0;
  const GDExtensionConstTypePtr args[3] = {property_list_changed_name().ptr(), watch.callable,
                                           &flags};
  std::int64_t result = -1;
  ptrcall(kObjectConnect, node, args, &result);
  if (result != 0) {
    destroy_callable(watch.callable);
    return false;
  }
  g_filter_on.store(true, std::memory_order_release);
  g_filter_watches.emplace(instance_id, watch);
  return true;
}

void filter_forget(std::uint64_t instance_id) {
  const auto it = g_filter_watches.find(instance_id);
  if (it != g_filter_watches.end()) {
    destroy_callable(it->second.callable);
    g_filter_watches.erase(it);
  }
}

void filter_take_changed(std::vector<std::uint64_t> *out) {
  out->clear();
  std::lock_guard<std::mutex> lock(g_filter_mutex);
  out->swap(g_filter_changed);
  g_filter_queued.clear();
}

bool filter_read(std::uint64_t instance_id, bool read_has_point, bool raw, std::int32_t *value,
                 bool *has_point) {
  void *node = g_iface.object_get_instance_from_id(instance_id);
  if (node == nullptr) {
    return false;
  }
  *value = control_filter(node, read_has_point, raw, has_point);
  return *value >= 0;
}

std::size_t filter_unwatch_all(bool leak) {
  g_filter_on.store(false, std::memory_order_release);
  std::size_t undone = 0;
  for (auto &entry : g_filter_watches) {
    void *node = leak || g_root_finalized ? nullptr
                                        : g_iface.object_get_instance_from_id(entry.first);
    if (node != nullptr) {
      const GDExtensionConstTypePtr args[2] = {property_list_changed_name().ptr(),
                                               entry.second.callable};
      ptrcall(kObjectDisconnect, node, args, nullptr);
      ++undone;
    }
    destroy_callable(entry.second.callable);
  }
  g_filter_watches.clear();
  std::lock_guard<std::mutex> lock(g_filter_mutex);
  g_filter_changed.clear();
  g_filter_queued.clear();
  return undone;
}

std::size_t filter_watch_count() { return g_filter_watches.size(); }

std::uint64_t filter_calls_while_off() {
  return g_filter_calls_off.load(std::memory_order_relaxed);
}

std::size_t adopt_held() {
  std::size_t n = 0;
  {
    std::lock_guard<std::mutex> lock(g_res_mutex);
    n += g_refusal_records.size() + g_warm.size() + g_reload_sources.size() + g_reload_entries.size() + g_refused.size();
  }
  {
    std::lock_guard<std::mutex> lock(g_stage_mutex);
    n += g_stage_queue.size() + g_stage_pending.size();
  }
  {
    std::lock_guard<std::mutex> lock(g_queue_mutex);
    n += g_queue.size() + g_queued.size();
  }
  {
    std::lock_guard<std::mutex> lock(g_pta_mutex);
    n += g_pta_sub_wait.size();
  }
  n += g_mat_refused_items.size() + g_mat_refused_shaders.size() + g_cim_synthetic.size() +
       g_walk_material_items.size();
  if (!g_tag_active.load(std::memory_order_seq_cst)) {
    std::lock_guard<std::mutex> lock(g_node_mutex);
    n += g_item_nodes.size() + g_tag_entered.size();
  }
  return n;
}

void adopt_census_attach(bool dummy_host) {
  if (dummy_host) return;
  std::lock_guard<std::mutex> lock(g_res_mutex);
  if (!g_census.built) g_census_wanted.store(true, std::memory_order_relaxed);
}

void adopt_census_detach() {
  std::lock_guard<std::mutex> lock(g_res_mutex);
  g_census_wanted.store(false, std::memory_order_relaxed);
  if (!g_census.built) {
    g_census_walk = CensusWalk();
    g_res_stats.census_ns = g_res_stats.census_slices = 0;
    g_res_stats.census_slice_max_ns = g_res_stats.census_unit_max_ns = 0;
    g_res_stats.census_unit_max_kind.clear();
    g_res_stats.census_unit_max_path.clear();
    g_res_stats.census_unit_max_entries = 0;
    g_res_stats.census_listing_mode.clear();
    g_res_stats.census_imported_hits = 0;
  }
}

void adopt_census_frame(std::uint64_t budget_us, std::uint64_t (*clock)()) {
  if (!g_census_wanted.load(std::memory_order_relaxed)) return;
  const auto tick = clock ? clock : now_ns;
  adopt_census_step(tick() + budget_us * 1000, tick);
}

bool adopt_census_step(std::uint64_t deadline, std::uint64_t (*clock)()) {
  if (!adopt_binds_ready(nullptr)) return false;
  std::lock_guard<std::mutex> lock(g_res_mutex);
  return census_step_locked(deadline, clock ? clock : now_ns);
}

#ifdef GRC_ADOPT_TEST
std::vector<std::string> adopt_census_test_snapshot() {
  std::lock_guard<std::mutex> lock(g_res_mutex);
  const auto &result = g_census.built ? g_census : g_census_walk.result;
  std::vector<std::string> out;
  out.push_back(g_census.built ? "built" : "partial");
  for (const auto &p : result.paths) out.push_back(p.path + ":" + std::to_string(static_cast<int>(p.kind)));
  for (auto font : g_census_walk.fonts) out.push_back("font:" + std::to_string(font));
  for (const auto &p : result.pages) out.push_back("page:" + std::to_string(p.font) + ":" +
      std::to_string(p.size[0]) + ":" + std::to_string(p.size[1]) + ":" + std::to_string(p.page));
  for (const auto &p : result.compressed) out.push_back("compressed:" + std::to_string(p.first) + ":" + p.second);
  for (const auto &p : result.canvas_textures) out.push_back("canvas:" + std::to_string(p.first) + ":" + p.second);
  return out;
}
#endif

void adopt_process_reset() {
  std::lock_guard<std::mutex> lock(g_res_mutex);
  g_census = Census();
  g_census_walk = CensusWalk();
  g_census_wanted.store(false, std::memory_order_relaxed);
#ifdef GRC_ADOPT_TEST
  // Fake interfaces can replace builtins between fixtures.
  g_array_size = nullptr;
  for (int i = kLoaderExtensions; i <= kDirNavigational; ++i) g_bind[i] = nullptr;
  g_binds_resolved = false;
#endif
}

std::size_t adopt_release() {
  const std::size_t n = adopt_held();
  stage_end();
  RidMap<std::unique_ptr<RefSlot>> dropped;
  RidMap<WarmEntry> dropped_warm;
  {
    std::lock_guard<std::mutex> lock(g_res_mutex);
    std::swap(dropped_warm, g_warm);
    warm_reset_locked();
    std::swap(dropped, g_reload_sources);
    std::vector<ReloadEntry>().swap(g_reload_entries);
    g_reload_stats = ReloadStats();
    g_reload_entries_dropped = 0;
    g_texture_proofs.clear();
    g_canvas_resource_rids.clear();
    g_texture_draw_items.clear();
    g_refused = RidMap<Refusal>();
    g_refused_textures.store(0, std::memory_order_release);
    std::vector<RefusalRecord>().swap(g_refusal_records);
    g_refusal_records_dropped = 0;
    g_refusal_counts = RefusalCounts();
  }
  {
    std::lock_guard<std::mutex> lock(g_queue_mutex);
    std::vector<std::pair<std::uint64_t, RefKind>>().swap(g_queue);
    g_queued = RidMap<std::uint8_t>();
    g_queue_nonempty.store(false, std::memory_order_release);
  }
  {
    std::lock_guard<std::mutex> lock(g_pta_mutex);
    g_pta_stats = EmitterAdoptStats();
    g_pta_sub_wait.clear();
  }
  g_mat_refused_items.clear();
  g_mat_refused_shaders.clear();
  g_cim_synthetic.clear();
  std::vector<std::uint64_t>().swap(g_walk_material_items);
  if (!g_tag_active.load(std::memory_order_seq_cst)) {
    std::lock_guard<std::mutex> lock(g_node_mutex);
    std::unordered_map<std::uint64_t, std::uint64_t>().swap(g_item_nodes);
    std::unordered_set<std::uint64_t>().swap(g_tag_entered);
  }
  return n;
}

// ===================================================================== VS2: the node route
//
// viewport-surfaces-design.md Q3b(3). A scene ViewportTexture's proxy is re-pointed with a base the
// dummy renderer returns as RID() and no call names its viewport, so the hooks leave it
// `proxy-unresolved`. The first frame a live item's command names such a proxy, the item's node is
// asked: its Object-typed properties holding a Resource are read (Object.get_property_list /
// Object.get), and one level deeper for each such Resource (an AtlasTexture's atlas, a
// ShaderMaterial's `shader_parameter/*` uniforms, a CanvasTexture's channels, a StyleBoxTexture's
// texture, a theme override's style box), for a ViewportTexture whose get_rid() is the proxy; its
// local scene's get_node_or_null(viewport_path) is the Viewport. A ViewportTexture with no local
// scene or path is skipped before get_rid() (which would mint a placeholder proxy for one never
// set up). Main thread; every bind is kVpBinds' (hash-pinned).

namespace {

void *g_vt_tag = nullptr;
void *g_resource_tag = nullptr;
void *g_viewport_tag = nullptr;
// (proxy, base, viewport) re-resolutions already made this stream, so a proxy the mirror still
// leaves unresolved is not re-pointed (and re-versioned) every frame. Main thread only.
std::set<std::array<std::uint64_t, 3>> g_reresolved;

// Before the node route (rendered late leg, design Q3b(2)): a proxy re-pointed after the arm to a
// pre-arm texture the mirror never adopted (AnimatedTexture's frame switch names an image nothing
// drew yet) is unresolved in the mirror, where a born capture knows the image and binds it. Its
// current registry record (kept by the update hook) names the base: a placeholder is adopted as
// such, a render target names its viewport, a plain texture is materialized; the proxy is then
// re-resolved with hook_texture_proxy_update's taps. Returns the proxies re-resolved.
std::size_t reresolve_from_registry(Mirror &mirror,
                                    const std::vector<Mirror::UnresolvedProxyUse> &uses,
                                    std::uint64_t frame) {
  if (!rs::registry_on()) return 0;
  std::size_t count = 0;
  std::set<std::uint64_t> done;
  for (const auto &use : uses) {
    if (!done.insert(use.proxy).second) continue;
    rs::RegistryProxy rec;
    if (!rs::registry_proxy(use.proxy, &rec)) continue;
    std::uint64_t base = rec.base, viewport = rec.viewport, rt_viewport = 0;
    bool ready = viewport != 0;
    if (!ready && base != 0 && render_target_viewport(base, &rt_viewport)) {
      viewport = rt_viewport;
      base = 0;
      ready = true;
    } else if (!ready && base != 0 && !rs::registry_proxy(base, nullptr)) {
      rs::RegistryKind kind = rs::RegistryKind::Texture2d;
      if (!mirror.knows_texture(base)) {
        // Lean detach releases readable image entries. The retained proxy still supplies its
        // exact next-frame RID, so an unregistered image must reach the rendered getter too.
        if (rs::registry_lookup(base, &kind) && kind == rs::RegistryKind::TexturePlaceholder) {
          hooks_adopt_placeholder(base, frame);
        } else {
          materialize(base, RefKind::Texture);  // gated as every reference is (GRC_ADOPT=arm)
        }
      }
      ready = mirror.knows_texture(base);
    }
    if (!ready || !g_reresolved.insert({use.proxy, base, viewport}).second) continue;
    hooks_reresolve_proxy(use.proxy, base, viewport, frame);
    ++count;
  }
  return count;
}

// `object`'s viewport RID when it is a ViewportTexture whose proxy is `proxy` and whose scene path
// resolves to a Viewport; 0 otherwise (and *matched false).
std::uint64_t viewport_texture_target(void *object, std::uint64_t proxy, bool *matched) {
  *matched = false;
  void *vt = as(object, g_vt_tag);
  if (vt == nullptr) {
    return 0;
  }
  void *scene = nullptr;
  vp_ptrcall(kVpResourceGetLocalScene, vt, nullptr, &scene);
  if (scene == nullptr) {
    return 0;
  }
  Builtin path(GDEXTENSION_VARIANT_TYPE_NODE_PATH);
  vp_ptrcall(kVpVtGetViewportPath, vt, nullptr, path.ptr());
  const GDExtensionConstTypePtr args[1] = {path.ptr()};
  void *node = nullptr;
  vp_ptrcall(kVpNodeGetNodeOrNull, scene, args, &node);
  void *vp = as(node, g_viewport_tag);
  if (vp == nullptr) {
    return 0;  // an empty or broken path: the texture cannot be this frame's viewport
  }
  if (get_rid(kResourceGetRid, vt) != proxy) {
    return 0;
  }
  *matched = true;
  return get_rid(kViewportGetViewportRid, vp);
}

// Walks `object`'s Object-typed properties (Resources only, never Nodes) for the ViewportTexture
// of `proxy`, descending `depth` more Resource levels. `seen` bounds the work and breaks cycles.
std::uint64_t search_properties(void *object, std::uint64_t proxy, int depth,
                                std::unordered_set<void *> *seen, bool *matched) {
  Builtin list(GDEXTENSION_VARIANT_TYPE_ARRAY);
  vp_ptrcall(kVpObjectGetPropertyList, object, nullptr, list.ptr());
  const std::int64_t n = array_size(list.ptr());
  std::vector<std::string> names;
  for (std::int64_t i = 0; i < n; ++i) {
    void *entry = g_iface.array_operator_index_const(list.ptr(), i);
    if (entry == nullptr || g_iface.variant_get_type(entry) != GDEXTENSION_VARIANT_TYPE_DICTIONARY) {
      continue;
    }
    Builtin dict(GDEXTENSION_VARIANT_TYPE_DICTIONARY);
    g_iface.get_variant_to_type_constructor(GDEXTENSION_VARIANT_TYPE_DICTIONARY)(dict.ptr(), entry);
    VariantSlot type;
    dict_get(dict.ptr(), "type", &type);
    std::int64_t t = 0;
    if (!variant_as(&type, GDEXTENSION_VARIANT_TYPE_INT, &t) ||
        t != GDEXTENSION_VARIANT_TYPE_OBJECT) {
      continue;
    }
    VariantSlot name;
    dict_get(dict.ptr(), "name", &name);
    if (name.type() == GDEXTENSION_VARIANT_TYPE_STRING) {
      Builtin text(GDEXTENSION_VARIANT_TYPE_STRING);
      g_iface.get_variant_to_type_constructor(GDEXTENSION_VARIANT_TYPE_STRING)(text.ptr(), name.data);
      std::string utf8 = utf8_of(text.ptr());
      // `script` and `theme` hold no draw texture and a Theme's property list is every item.
      if (!utf8.empty() && utf8 != "script" && utf8 != "theme") names.push_back(std::move(utf8));
    }
  }
  std::vector<std::pair<std::unique_ptr<VariantSlot>, void *>> deeper;
  for (const std::string &utf8 : names) {
    if (seen->size() >= 512) break;
    StringName key(utf8.c_str());
    const GDExtensionConstTypePtr args[1] = {key.ptr()};
    auto value = std::make_unique<VariantSlot>();
    vp_ptrcall(kVpObjectGet, object, args, value->data);
    if (value->type() != GDEXTENSION_VARIANT_TYPE_OBJECT) continue;
    void *child = nullptr;
    g_iface.get_variant_to_type_constructor(GDEXTENSION_VARIANT_TYPE_OBJECT)(&child, value->data);
    if (as(child, g_resource_tag) == nullptr || !seen->insert(child).second) continue;
    const std::uint64_t vp = viewport_texture_target(child, proxy, matched);
    if (*matched) return vp;
    if (depth > 0) deeper.emplace_back(std::move(value), child);
  }
  for (auto &d : deeper) {
    const std::uint64_t vp = search_properties(d.second, proxy, depth - 1, seen, matched);
    if (*matched) return vp;
  }
  return 0;
}

}  // namespace

void adopt_set_viewports_live(bool live) {
  g_vp_live.store(live, std::memory_order_seq_cst);
  if (!live) {
    g_reresolved.clear();
    if (!g_res_active.load(std::memory_order_seq_cst) &&
        !g_tag_active.load(std::memory_order_seq_cst)) {
      // The node route was the map's only user: node_added and the map go with it.
      node_map_disconnect_now();
      std::lock_guard<std::mutex> lock(g_node_mutex);
      g_item_nodes.clear();
      g_tag_entered.clear();
    }
    return;
  }
  g_vp_main = std::this_thread::get_id();
  std::string missing;
  if (!adopt_binds_ready(&missing)) {
    return;  // the arm refuses adopt-unavailable; a born stream's node route stays a no-op
  }
  g_reresolved.clear();
  g_mat_tags.resolve();
  g_vt_tag = Tags::tag("ViewportTexture");
  g_resource_tag = Tags::tag("Resource");
  g_viewport_tag = Tags::tag("Viewport");
  const bool fresh = !g_node_added_connected;
  node_map_connect();
  if (fresh && g_node_added_connected) {
    // Items already in the tree (a stream started after its scene, no arm walk to fill the map).
    void *tree = scene_tree();
    void *root = tree != nullptr ? get_object(kSceneTreeGetRoot, tree) : nullptr;
    if (root != nullptr) {
      std::lock_guard<std::mutex> lock(g_node_mutex);
      fill_map(root, g_mat_tags.canvas_item);
    }
  }
}

std::size_t resolve_unresolved_proxies(std::uint64_t frame) {
  if (!g_vp_live.load(std::memory_order_acquire) || !g_vp_binds_resolved || !g_binds_resolved ||
      g_vt_tag == nullptr || std::this_thread::get_id() != g_vp_main || !mirror_enabled()) {
    return 0;
  }
  Mirror &mirror = mirror_instance();
  std::vector<Mirror::UnresolvedProxyUse> uses = mirror.unresolved_proxy_uses();
  if (uses.empty()) {
    return 0;
  }
  const std::uint64_t t0 = now_ns();
  const std::size_t reresolved = reresolve_from_registry(mirror, uses, frame);
  if (reresolved != 0) {
    std::lock_guard<std::mutex> lock(g_res_mutex);
    g_res_stats.proxies_reresolved += static_cast<std::uint32_t>(reresolved);
    uses = mirror.still_unresolved(std::move(uses));
  }
  const char *sabotage = grc::rs::env("GRC_VIEWPORT_SABOTAGE");
  if (uses.empty() || (sabotage != nullptr && std::strcmp(sabotage, "no-node-route") == 0)) {
    return 0;
  }
  // proxy -> its items, in first-seen order
  std::vector<std::pair<std::uint64_t, std::vector<std::uint64_t>>> by_proxy;
  for (const auto &use : uses) {
    if (use.item == 0) continue;  // a parameter or diffuse consumer: no node to search; a later
                                  // consumer event with an item routes it
    auto it = std::find_if(by_proxy.begin(), by_proxy.end(),
                           [&](const auto &p) { return p.first == use.proxy; });
    if (it == by_proxy.end()) {
      by_proxy.push_back({use.proxy, {use.item}});
    } else if (std::find(it->second.begin(), it->second.end(), use.item) == it->second.end()) {
      it->second.push_back(use.item);
    }
  }
  std::size_t bound = 0, missed = 0, items = 0;
  for (const auto &entry : by_proxy) {
    std::uint64_t viewport = 0;
    bool matched = false;
    for (std::uint64_t item_rid : entry.second) {
      void *item = node_of(item_rid);
      if (item == nullptr) continue;
      ++items;
      std::unordered_set<void *> seen;
      viewport = search_properties(item, entry.first, 1, &seen, &matched);
      if (matched) break;
    }
    hooks_proxy_node_route_result(entry.first, matched ? viewport : 0, frame);
    if (matched && viewport != 0) ++bound;
    else ++missed;
  }
  const std::uint64_t ns = now_ns() - t0;
  std::lock_guard<std::mutex> lock(g_res_mutex);
  ++g_res_stats.node_route_passes;
  g_res_stats.node_route_items += static_cast<std::uint32_t>(items);
  g_res_stats.node_route_bound += static_cast<std::uint32_t>(bound);
  g_res_stats.node_route_missed += static_cast<std::uint32_t>(missed);
  g_res_stats.node_route_ns += ns;
  return bound;
}

}  // namespace rs
}  // namespace grc

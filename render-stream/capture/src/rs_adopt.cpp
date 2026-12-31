#include "rs_platform.h"
#include "rs_dev_paths.h"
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

#include "rs_adopt_internal.h"

namespace grc {
namespace rs {

namespace {
// ------------------------------------------------------------------ the engine-free application

bool same_xform(const rs2::Xform &a, const rs2::Xform &b) { return a == b; }
bool same_color(const rs2::Color4 &a, const rs2::Color4 &b) { return a == b; }
}  // namespace

namespace rs_adopt_impl {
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
  // CG1: the back-buffer state a node set through its setters.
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
  if (item.light_mask != 1) mirror.adopted_light_mask(item.light_mask);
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
}  // namespace rs_adopt_impl

namespace {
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
    const char *vs = GRC_TEST_SWITCH("GRC_VIEWPORT_SABOTAGE");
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
    {"CanvasItem", "get_light_mask", 3905245786LL},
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
    {"Node2D", "get_scale", 3341600327LL},
    {"Parallax2D", "get_repeat_size", 3341600327LL},
    {"Parallax2D", "get_repeat_times", 3905245786LL},
    // CG1, every one const.
    {"CanvasItem", "get_clip_children_mode", 3581808349LL},  // -> CanvasItem.ClipChildrenMode
    {"CanvasGroup", "get_clear_margin", 1740695150LL},       // -> float
    {"CanvasGroup", "get_fit_margin", 1740695150LL},         // -> float
    {"CanvasGroup", "is_using_mipmaps", 36873697LL},         // -> bool
    {"BackBufferCopy", "get_copy_mode", 3271169440LL},       // -> BackBufferCopy.CopyMode
    {"BackBufferCopy", "get_rect", 1639390495LL},            // -> Rect2
    // UIT, const.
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

// Entries absent from this table retain the current signature and requirement.
// An unavailable method disables the operation that depends on it. An inapplicable
// method describes state this engine cannot have.
enum class BindChange { Hash, Inapplicable, Unavailable, RawFilter };
struct SceneBindChange {
  BindId id;
  BindChange change;
  std::int64_t hash = 0;
};
constexpr SceneBindChange kLegacySceneBinds[] = {
    {kObjectConnect, BindChange::Hash, 1469446357LL},
    {kDirBegin, BindChange::Hash, 2018049411LL},
    {kRsShaderGetDefaultTexture, BindChange::Hash, 2523186822LL},
    {kShaderGetDefaultTextureParameter, BindChange::Hash, 3823812009LL},
    {kParallax2dGetRepeatSize, BindChange::Inapplicable},
    {kParallax2dGetRepeatTimes, BindChange::Inapplicable},
    {kRsCanvasItemGetInstanceShaderParameterList, BindChange::Inapplicable},
    {kRsCanvasItemGetInstanceShaderParameter, BindChange::Inapplicable},
    {kRsCanvasItemGetInstanceShaderParameterDefault, BindChange::Inapplicable},
    {kRsMultimeshGetCustomAabb, BindChange::Inapplicable},
    {kControlGetMouseFilterWithOverride, BindChange::RawFilter},
    {kLoaderGetCachedRef, BindChange::Unavailable},
    {kLoaderListDirectory, BindChange::Unavailable},
    {kResourceSetPathCache, BindChange::Unavailable},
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
}  // namespace

namespace rs_adopt_impl {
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
}  // namespace rs_adopt_impl

namespace {
bool resolve_binds(std::string *missing) {
  if (g_iface.classdb_get_method_bind == nullptr || g_iface.object_method_bind_ptrcall == nullptr ||
      g_iface.classdb_get_class_tag == nullptr || g_iface.object_cast_to == nullptr ||
      g_iface.ref_get_object == nullptr || g_iface.ref_set_object == nullptr ||
      !g_iface.image_access() || g_iface.variant_get_ptr_constructor == nullptr ||
      g_iface.variant_get_ptr_destructor == nullptr ||
      g_iface.get_variant_to_type_constructor == nullptr ||
      g_iface.get_variant_from_type_constructor == nullptr || g_iface.variant_destroy == nullptr ||
      g_iface.variant_get_ptr_builtin_method == nullptr ||
      g_iface.array_operator_index_const == nullptr ||
      g_iface.string_new_with_utf8_chars == nullptr || g_iface.string_to_utf8_chars == nullptr ||
      g_iface.classdb_construct_object2 == nullptr || g_iface.object_destroy == nullptr ||
      (!g_iface.object_callbacks && g_iface.callable_custom_create2 == nullptr) ||
      g_iface.object_get_instance_from_id == nullptr || g_iface.get_godot_version2 == nullptr) {
    *missing = "GDExtension interface (method binds, cast_to, refs, variants, arrays, objects, "
               "callables)";
    return false;
  }
  for (int i = 0; i < kBindCount; ++i) {
    if (i == kItemGetLightMask) continue;  // resolved only for a version 3 adoption
    auto spec = kBinds[i];
    if (engine_profile().legacy_scene_api) {
      for (const auto &entry : kLegacySceneBinds) {
        if (entry.id != i) continue;
        if (entry.change == BindChange::Hash) spec.hash = entry.hash;
        else if (entry.change == BindChange::RawFilter) g_bind[i] = g_bind[kControlGetMouseFilter];
        else spec.method = nullptr;
        break;
      }
      if (!spec.method) continue;
    }
    if (!g_bind[i]) g_bind[i] = method_bind(spec.cls, spec.method, spec.hash);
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
  // This family lacks the HDR setter, so it never goes live. Fail closed if requested.
  if (engine_profile().legacy_scene_api) {
    *missing = "RenderingServer.viewport_get_update_mode";
    return false;
  }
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
}  // namespace

namespace rs_adopt_impl {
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
  if (opts.light_mask) a.light_mask = static_cast<std::uint32_t>(get_int(kItemGetLightMask, item));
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
    // What the engine sends (parallax_layer.cpp). 4.5.1 and 4.7.2 send mirroring times the layer's
    // own scale at tree entry, while get_scale() also holds the scroll scale: exact at a scroll
    // scale of 1, and the next scroll or camera move sends the true value. On 4.1.1 get_scale() is
    // what is sent.
    float scale[2] = {1.0f, 1.0f};
    get_vector2(kNode2dGetScale, node, scale);
    a.mirroring_xy[0] *= scale[0];
    a.mirroring_xy[1] *= scale[1];
    a.mirroring = a.mirroring_xy[0] != 0.0f || a.mirroring_xy[1] != 0.0f;
  }
  if (tags.parallax2d && as(node, tags.parallax2d) != nullptr) {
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
}  // namespace rs_adopt_impl

namespace {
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
}  // namespace

namespace rs_adopt_impl {
void *g_callback_target = nullptr;
}

void adopt_set_callback_target(void *target) { g_callback_target = target; }

bool adopt_binds_ready(std::string *missing) {
  if (g_iface.object_callbacks && !g_callback_target) {
    if (missing) *missing = "SceneTree.node_added target";
    return false;
  }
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
  if (config.light_mask && g_bind[kItemGetLightMask] == nullptr) {
    const auto &bind = kBinds[kItemGetLightMask];
    g_bind[kItemGetLightMask] = method_bind(bind.cls, bind.method, bind.hash);
    if (g_bind[kItemGetLightMask] == nullptr) {
      stats.error = "adopt-unavailable: CanvasItem.get_light_mask";
      return stats;
    }
  }
  walker.opts.light_mask = config.light_mask;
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

namespace {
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
  s.hdr_2d = g_vp_bind[kVpIsUsingHdr2d] && vp_bool(kVpIsUsingHdr2d, vp);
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
}  // namespace

namespace rs_adopt_impl {
std::string utf8_of(const void *string) {
  const GDExtensionInt n = g_iface.string_to_utf8_chars(string, nullptr, 0);
  if (n <= 0) {
    return std::string();
  }
  std::string out(static_cast<std::size_t>(n), '\0');
  g_iface.string_to_utf8_chars(string, &out[0], n);
  return out;
}
}  // namespace rs_adopt_impl

}  // namespace rs
}  // namespace grc

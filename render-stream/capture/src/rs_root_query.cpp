#include "rs_root_query.h"

#include <cstring>
#include <cstdio>

#include "abi.h"
#include "engine_profile.h"
#include "iface.h"
#include "rs_mirror.h"
#include "rs_variant.h"

namespace grc {
namespace rs {

namespace {

// Method hashes from `godot --dump-extension-api` of Godot 4.5.1
// (4.5.1.stable.official.f62fdbde1, the commit the release template is built
// from). A hash that does not match the running engine makes
// classdb_get_method_bind return null, which fails the query; it never calls
// a different method.
constexpr int64_t kEngineGetMainLoop = 1016888095LL;       // Engine.get_main_loop() -> MainLoop
constexpr int64_t kSceneTreeGetRoot = 1757182445LL;        // SceneTree.get_root() -> Window
constexpr int64_t kViewportGetViewportRid = 2944877500LL;  // Viewport.get_viewport_rid() -> RID
constexpr int64_t kViewportGetWorld2d = 2339128592LL;      // Viewport.get_world_2d() -> World2D
constexpr int64_t kWorld2dGetCanvas = 2944877500LL;        // World2D.get_canvas() -> RID
constexpr int64_t kViewportGetCanvasTransform = 3814499831LL;  // Viewport.get_canvas_transform() -> Transform2D
constexpr int64_t kViewportGetCanvasCullMask = 3905245786LL;   // Viewport.get_canvas_cull_mask() -> int (uint32)
constexpr int64_t kViewportGetVisibleRect = 1639390495LL;      // Viewport.get_visible_rect() -> Rect2
constexpr int64_t kRenderingServerGetDefaultClearColor = 3200896285LL;  // RenderingServer.get_default_clear_color() -> Color

// Gate 1 (G1a) root geometry, same dump. Every integer and enum return is
// encoded as int64 and a float return as double (core/variant/method_ptrcall.h).
constexpr int64_t kWindowGetContentScaleSize = 3690982128LL;     // Window.get_content_scale_size() -> Vector2i
constexpr int64_t kWindowGetContentScaleMode = 161585230LL;      // Window.get_content_scale_mode() -> Window.ContentScaleMode
constexpr int64_t kWindowGetContentScaleAspect = 4158790715LL;   // Window.get_content_scale_aspect() -> Window.ContentScaleAspect
constexpr int64_t kWindowGetContentScaleStretch = 536857316LL;   // Window.get_content_scale_stretch() -> Window.ContentScaleStretch
constexpr int64_t kWindowGetContentScaleFactor = 1740695150LL;   // Window.get_content_scale_factor() -> float (double on ptrcall)
constexpr int64_t kWindowGetSize = 3690982128LL;                 // Window.get_size() -> Vector2i
constexpr int64_t kViewportGetFinalTransform = 3814499831LL;     // Viewport.get_final_transform() -> Transform2D
// Gate 2 (G2a): the root viewport's default canvas-item texture filter and repeat, read once at
// arm because main.cpp sets them before the extension loads. Hashes from
// the same dump. Evidence only in G2a; G2b2 makes them the transaction scalars.
constexpr int64_t kViewportGetDefaultTextureFilter = 896601198LL;   // -> Viewport.DefaultCanvasItemTextureFilter
constexpr int64_t kViewportGetDefaultTextureRepeat = 4049774160LL;  // -> Viewport.DefaultCanvasItemTextureRepeat
// Root Window setters share the Vector2i -> void method hash.
constexpr int64_t kWindowSetMinSize = 1130785943LL;              // Window.set_min_size(Vector2i) -> void
constexpr int64_t kWindowSetSize = 1130785943LL;                 // Window.set_size(Vector2i) -> void
constexpr int64_t kEngineGetProcessFrames = 3905245786LL;       // Engine.get_process_frames() -> int
constexpr int64_t kWindowGetMinSize = 3690982128LL;              // Window.get_min_size() -> Vector2i
// Gate 6, from the same dump (extension_api.json of 4.5.1-stable).
constexpr int64_t kViewportGetOversampling = 1740695150LL;       // Viewport.get_oversampling() -> float (double on ptrcall)
constexpr int64_t kViewportIsSnap2dTransforms = 36873697LL;      // Viewport.is_snap_2d_transforms_to_pixel_enabled() -> bool
constexpr int64_t kViewportIsSnap2dVertices = 36873697LL;        // Viewport.is_snap_2d_vertices_to_pixel_enabled() -> bool
constexpr int64_t kViewportGetStretchTransform = 3814499831LL;   // Viewport.get_stretch_transform() -> Transform2D
constexpr int64_t kProjectSettingsGetSettingWithOverride = 2760726917LL;  // (StringName) -> Variant

// A bool, int or float project setting as a number.
bool numeric_setting(const char *path, double *out) {
  void *settings = singleton_object("ProjectSettings");
  GDExtensionMethodBindPtr bind = method_bind("ProjectSettings", "get_setting_with_override",
                                              kProjectSettingsGetSettingWithOverride);
  if (settings == nullptr || bind == nullptr || g_iface.object_method_bind_ptrcall == nullptr ||
      g_iface.variant_destroy == nullptr) {
    return false;
  }
  StringName name(path);
  alignas(8) unsigned char ret[24] = {};  // a NIL Variant
  const GDExtensionConstTypePtr args[1] = {name.ptr()};
  g_iface.object_method_bind_ptrcall(bind, settings, args, ret);
  const DecodedParam value = decode_variant(ret);
  g_iface.variant_destroy(ret);
  if (value.status != "ok" || value.f.empty() ||
      (value.type != "bool" && value.type != "int" && value.type != "float")) {
    return false;
  }
  *out = value.f[0];
  return true;
}

// Older viewports expose only final = stretch * global. Solve for the basis
// first, then remove the transformed translation. A singular global has no inverse.
bool read_stretch(void *root, RootInfo *info) {
  Transform2D global{};
  if (!call_value_getter(method_bind("Viewport", "get_global_canvas_transform", 3814499831LL),
                         root, &global, sizeof(global))) return false;
  const auto &[x, y, origin] = global.columns;
  const double det = double(x.x) * y.y - double(x.y) * y.x;
  if (!std::isfinite(det) || det == 0) return false;
  const auto &f = info->final_transform;
  auto &s = info->stretch_transform;
  for (int i = 0; i < 2; ++i) {
    s[i] = static_cast<float>((double(f[i]) * y.y - double(f[i + 2]) * x.y) / det);
    s[i + 2] = static_cast<float>((double(f[i + 2]) * x.x - double(f[i]) * y.x) / det);
    s[i + 4] = f[i + 4] - s[i] * origin.x - s[i + 2] * origin.y;
  }
  return true;
}

void note(RootInfo *info, const char *step) {
  if (info->failed_step.empty()) {
    info->failed_step = step;
  }
}

}  // namespace

bool project_render_thread_separate() {
  double model = 0;
  return numeric_setting("rendering/driver/threads/thread_model", &model) && model == 2;
}

RootInfo root_query_run() {
  RootInfo info;
  if (g_root_finalized) {
    note(&info, "root-finalized");
    return info;
  }

  std::fprintf(stderr, "[grc] root-call: query\n");
  // 8 does not depend on the scene tree, so it runs whatever happens above it.
  {
    void *rs = singleton_object("RenderingServer");
    GDExtensionMethodBindPtr bind = method_bind("RenderingServer", "get_default_clear_color",
                                                kRenderingServerGetDefaultClearColor);
    Color color = {};
    if (call_value_getter(bind, rs, &color, sizeof(color))) {
      info.clear_color = {color.r, color.g, color.b, color.a};
    } else {
      note(&info, "RenderingServer.get_default_clear_color");
    }
  }

  // 1. Engine.get_main_loop() -> SceneTree.
  void *tree = nullptr;
  {
    void *engine = singleton_object("Engine");
    void *loop = nullptr;
    if (!call_object_getter(method_bind("Engine", "get_main_loop", kEngineGetMainLoop), engine,
                            &loop) ||
        loop == nullptr) {
      note(&info, "Engine.get_main_loop");
    } else {
      tree = cast_to(loop, "SceneTree");
      if (tree == nullptr) {
        note(&info, "Engine.get_main_loop:not-a-SceneTree");
      }
    }
  }

  // 2. SceneTree.get_root() -> Window (a Viewport).
  void *root = nullptr;
  if (tree != nullptr) {
    void *window = nullptr;
    if (!call_object_getter(method_bind("SceneTree", "get_root", kSceneTreeGetRoot), tree,
                            &window) ||
        window == nullptr) {
      note(&info, "SceneTree.get_root");
    } else {
      root = cast_to(window, "Viewport");
      if (root == nullptr) {
        note(&info, "SceneTree.get_root:not-a-Viewport");
      }
    }
  }

  if (root == nullptr) {
    // Steps 3-7 need the root viewport; their values stay zero.
    note(&info, "SceneTree.get_root");
    info.ok = false;
    return info;
  }

  // 3. Viewport.get_viewport_rid().
  {
    uint64_t rid = 0;
    if (!call_rid_getter(method_bind("Viewport", "get_viewport_rid", kViewportGetViewportRid),
                         root, &rid) ||
        rid == 0) {
      note(&info, "Viewport.get_viewport_rid");
    } else {
      info.viewport_rid = rid;
    }
  }

  // 4. Viewport.get_world_2d() -> Ref<World2D>, then World2D.get_canvas().
  {
    RefHolder world;
    if (!world.call(method_bind("Viewport", "get_world_2d", kViewportGetWorld2d), root) ||
        world.object() == nullptr) {
      note(&info, "Viewport.get_world_2d");
    } else {
      uint64_t rid = 0;
      if (!call_rid_getter(method_bind("World2D", "get_canvas", kWorld2dGetCanvas),
                           world.object(), &rid) ||
          rid == 0) {
        note(&info, "World2D.get_canvas");
      } else {
        info.canvas_rid = rid;
      }
    }
    // ~RefHolder drops the reference the ptrcall took.
  }

  // 5. Viewport.get_canvas_transform().
  {
    Transform2D xform = {};
    if (call_value_getter(
            method_bind("Viewport", "get_canvas_transform", kViewportGetCanvasTransform), root,
            &xform, sizeof(xform))) {
      info.canvas_xform = {xform.columns[0].x, xform.columns[0].y, xform.columns[1].x,
                           xform.columns[1].y, xform.columns[2].x, xform.columns[2].y};
    } else {
      note(&info, "Viewport.get_canvas_transform");
    }
  }

  // 6. Viewport.get_canvas_cull_mask(): ptrcall encodes every integer as int64.
  {
    int64_t mask = 0;
    if (call_int_getter(
            method_bind("Viewport", "get_canvas_cull_mask", kViewportGetCanvasCullMask), root,
            &mask)) {
      info.canvas_cull_mask = static_cast<uint32_t>(mask);
    } else {
      note(&info, "Viewport.get_canvas_cull_mask");
    }
  }

  // 7. Viewport.get_visible_rect().
  {
    Rect2 rect = {};
    if (call_value_getter(method_bind("Viewport", "get_visible_rect", kViewportGetVisibleRect),
                          root, &rect, sizeof(rect))) {
      info.visible_rect = {rect.position.x, rect.position.y, rect.size.x, rect.size.y};
    } else {
      note(&info, "Viewport.get_visible_rect");
    }
  }

  // 9-11. The root Window's content scale and size (gate 1, G1a).
  void *window = cast_to(root, "Window");
  if (window == nullptr) {
    note(&info, "SceneTree.get_root:not-a-Window");
  } else {
    info.window = window;
    int32_t size[2] = {0, 0};
    if (call_value_getter(
            method_bind("Window", "get_content_scale_size", kWindowGetContentScaleSize), window,
            size, sizeof(size))) {
      info.logical_size[0] = size[0];
      info.logical_size[1] = size[1];
    } else {
      note(&info, "Window.get_content_scale_size");
    }
    if (!call_int_getter(
            method_bind("Window", "get_content_scale_mode", kWindowGetContentScaleMode), window,
            &info.content_scale_mode)) {
      note(&info, "Window.get_content_scale_mode");
    }
    if (!call_int_getter(
            method_bind("Window", "get_content_scale_aspect", kWindowGetContentScaleAspect),
            window, &info.content_scale_aspect)) {
      note(&info, "Window.get_content_scale_aspect");
    }
    // Before integer scaling the only mode was fractional (zero).
    if (!engine_profile().legacy_scene_api && !call_int_getter(
            method_bind("Window", "get_content_scale_stretch", kWindowGetContentScaleStretch),
            window, &info.content_scale_stretch)) {
      note(&info, "Window.get_content_scale_stretch");
    }
    if (!call_value_getter(
            method_bind("Window", "get_content_scale_factor", kWindowGetContentScaleFactor),
            window, &info.content_scale_factor, sizeof(info.content_scale_factor))) {
      note(&info, "Window.get_content_scale_factor");
    }
    int32_t window_size[2] = {0, 0};
    if (call_value_getter(method_bind("Window", "get_size", kWindowGetSize), window, window_size,
                          sizeof(window_size))) {
      info.window_size[0] = window_size[0];
      info.window_size[1] = window_size[1];
    } else {
      note(&info, "Window.get_size");
    }
  }

  // 12. Viewport.get_final_transform().
  {
    Transform2D xform = {};
    if (call_value_getter(
            method_bind("Viewport", "get_final_transform", kViewportGetFinalTransform), root,
            &xform, sizeof(xform))) {
      info.final_transform = {xform.columns[0].x, xform.columns[0].y, xform.columns[1].x,
                              xform.columns[1].y, xform.columns[2].x, xform.columns[2].y};
    } else {
      note(&info, "Viewport.get_final_transform");
    }
  }

  // 13. Viewport.get_default_canvas_item_texture_filter/_repeat (G2a, evidence only: a failed
  // read leaves -1 and does not fail the root query, which gates 0 and 1 rely on).
  {
    int64_t value = 0;
    if (call_int_getter(method_bind("Viewport", "get_default_canvas_item_texture_filter",
                                    kViewportGetDefaultTextureFilter),
                        root, &value)) {
      info.default_texture_filter = value;
    }
    value = 0;
    if (call_int_getter(method_bind("Viewport", "get_default_canvas_item_texture_repeat",
                                    kViewportGetDefaultTextureRepeat),
                        root, &value)) {
      info.default_texture_repeat = value;
    }
  }

  // 14-16 (G6b): oversampling, snap flags and the stretch transform.
  {
    double oversampling = 0.0;
    if (engine_profile().legacy_scene_api) {
      RefHolder server;
      if (!server.call(method_bind("TextServerManager", "get_primary_interface", 905850878LL),
                       singleton_object("TextServerManager")) || !server.object()) {
        note(&info, "TextServerManager.get_primary_interface");
      } else if (!call_value_getter(method_bind("TextServer", "font_get_global_oversampling",
                                                1740695150LL),
                                    server.object(), &oversampling, sizeof(oversampling))) {
        note(&info, "TextServer.font_get_global_oversampling");
      } else {
        info.font_oversampling = static_cast<float>(oversampling);
      }
    } else if (call_value_getter(method_bind("Viewport", "get_oversampling", kViewportGetOversampling),
                          root, &oversampling, sizeof(oversampling))) {
      info.font_oversampling = static_cast<float>(oversampling);
    } else {
      note(&info, "Viewport.get_oversampling");
    }
    // A bool travels as one byte (GDExtensionBool); read it into a zeroed word.
    uint64_t flag = 0;
    if (call_value_getter(method_bind("Viewport", "is_snap_2d_transforms_to_pixel_enabled",
                                      kViewportIsSnap2dTransforms),
                          root, &flag, sizeof(flag))) {
      info.snap_2d_transforms = (flag & 0xFFu) != 0;
    } else {
      note(&info, "Viewport.is_snap_2d_transforms_to_pixel_enabled");
    }
    flag = 0;
    if (call_value_getter(method_bind("Viewport", "is_snap_2d_vertices_to_pixel_enabled",
                                      kViewportIsSnap2dVertices),
                          root, &flag, sizeof(flag))) {
      info.snap_2d_vertices = (flag & 0xFFu) != 0;
    } else {
      note(&info, "Viewport.is_snap_2d_vertices_to_pixel_enabled");
    }
    Transform2D xform = {};
    if (engine_profile().legacy_scene_api) {
      if (!read_stretch(root, &info)) note(&info, "Viewport.get_global_canvas_transform");
    } else if (call_value_getter(
            method_bind("Viewport", "get_stretch_transform", kViewportGetStretchTransform), root,
            &xform, sizeof(xform))) {
      info.stretch_transform = {xform.columns[0].x, xform.columns[0].y, xform.columns[1].x,
                                xform.columns[1].y, xform.columns[2].x, xform.columns[2].y};
    } else {
      note(&info, "Viewport.get_stretch_transform");
    }
  }

  info.ok = info.failed_step.empty();
  return info;
}

bool root_enforce_min_size(const RootInfo &info, std::string *detail) {
  if (g_root_finalized || info.window == nullptr) {
    *detail = "no root Window";
    return false;
  }
  if (info.logical_size[0] <= 0 || info.logical_size[1] <= 0) {
    *detail = "content_scale_size is " + std::to_string(info.logical_size[0]) + "x" +
              std::to_string(info.logical_size[1]);
    return false;
  }
  if (!call_void_vector2i(method_bind("Window", "set_min_size", kWindowSetMinSize), info.window,
                          info.logical_size[0], info.logical_size[1])) {
    *detail = "Window.set_min_size bind unavailable";
    return false;
  }
  return true;
}

bool root_set_min_size(const RootInfo &info, std::int32_t width, std::int32_t height,
                       std::string *detail) {
  if (g_root_finalized || info.window == nullptr) {
    *detail = "no root Window";
    return false;
  }
  if (width <= 0 || height <= 0) {
    *detail = "presentation size is " + std::to_string(width) + "x" + std::to_string(height);
    return false;
  }
  if (!call_void_vector2i(method_bind("Window", "set_min_size", kWindowSetMinSize), info.window,
                          width, height)) {
    *detail = "Window.set_min_size bind unavailable";
    return false;
  }
  return true;
}

bool root_resize_available(const RootInfo &info, std::string *detail) {
  if (g_root_finalized || info.window == nullptr) {
    *detail = "no root Window";
    return false;
  }
  if (!g_iface.object_method_bind_ptrcall ||
      !method_bind("Window", "set_min_size", kWindowSetMinSize) ||
      !method_bind("Window", "set_size", kWindowSetSize)) {
    *detail = "root Window size setters unavailable";
    return false;
  }
  return true;
}

void root_set_size(const RootInfo &info, std::int32_t width, std::int32_t height) {
  call_void_vector2i(method_bind("Window", "set_size", kWindowSetSize), info.window,
                    width, height);
}

std::int64_t root_process_frame() {
  std::int64_t frame = -1;
  call_int_getter(method_bind("Engine", "get_process_frames", kEngineGetProcessFrames),
                  singleton_object("Engine"), &frame);
  return frame;
}

bool root_get_min_size(void *window, std::int32_t out[2]) {
  if (g_root_finalized || window == nullptr) return false;
  std::fprintf(stderr, "[grc] root-call: get-min-size\n");
  std::int32_t size[2] = {0, 0};
  if (!call_value_getter(method_bind("Window", "get_min_size", kWindowGetMinSize), window, size,
                         sizeof(size))) {
    return false;
  }
  out[0] = size[0];
  out[1] = size[1];
  return true;
}

bool root_write_min_size(void *window, std::int32_t width, std::int32_t height) {
  if (g_root_finalized || window == nullptr) return false;
  std::fprintf(stderr, "[grc] root-call: write-min-size\n");
  return call_void_vector2i(method_bind("Window", "set_min_size", kWindowSetMinSize), window,
                            width, height);
}

const char *content_scale_mode_name(std::int64_t mode) {
  switch (mode) {
  case 0: return "disabled";
  case 1: return "canvas_items";
  case 2: return "viewport";
  }
  return "unknown";
}

const char *content_scale_aspect_name(std::int64_t aspect) {
  switch (aspect) {
  case 0: return "ignore";
  case 1: return "keep";
  case 2: return "keep_width";
  case 3: return "keep_height";
  case 4: return "expand";
  }
  return "unknown";
}

const char *content_scale_stretch_name(std::int64_t stretch) {
  switch (stretch) {
  case 0: return "fractional";
  case 1: return "integer";
  }
  return "unknown";
}

bool canvas2d_sampling_run(bool compatibility, rs2::Canvas2dInfo *out) {
  double nearest = 0.0;
  if (!numeric_setting("rendering/textures/default_filters/use_nearest_mipmap_filter", &nearest)) {
    return false;
  }
  out->mipmap_blend_nearest = nearest != 0.0;
  out->anisotropy = 4;
  out->mipmap_bias = 0.0f;
  if (compatibility) {
    double level = 0.0;
    if (!numeric_setting("rendering/textures/default_filters/anisotropic_filtering_level",
                         &level) ||
        level < 0.0 || level > 4.0) {
      return false;
    }
    out->anisotropy = 1u << static_cast<unsigned>(level);
  }
  return true;
}

void root_query_apply(const RootInfo &info) {
  mirror_set_root(info.viewport_rid, info.canvas_rid, info.canvas_xform);
  if (!info.ok) {
    mirror_fail_root_query(info.failed_step.empty() ? std::string("unknown") : info.failed_step);
  }
}

}  // namespace rs
}  // namespace grc

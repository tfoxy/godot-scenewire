// Root viewport query. Version-neutral: it fills render-stream/2
// (rs2_snapshot.h) values.
//
// The root viewport and its canvas exist before the capture library loads, so
// their RIDs and state cannot be observed through the hooks. They are read back
// at arm and after a presentation change through read-only ClassDB method binds
// (ptrcall), never through a RenderingServer slot:
//
//   1. Engine.get_main_loop()            -> SceneTree (checked with object_cast_to)
//   2. SceneTree.get_root()              -> Window, a Viewport (checked likewise)
//   3. Viewport.get_viewport_rid()       -> root viewport RID
//   4. Viewport.get_world_2d()           -> Ref<World2D>; World2D.get_canvas() -> root canvas RID
//   5. Viewport.get_canvas_transform()   -> session root_canvas_xform, canvas 1's transform
//   6. Viewport.get_canvas_cull_mask()   -> session viewport.canvas_cull_mask
//   7. Viewport.get_visible_rect()       -> session host_visible_rect (64x64 under --headless)
//   8. RenderingServer.get_default_clear_color() -> session clear_color
//
// Gate 1 adds the root geometry the
// session will declare, read through more read-only binds on the root Window:
//
//   9. Window.get_content_scale_size()     -> logical size (the project's viewport size)
//  10. Window.get_content_scale_mode/aspect/stretch/factor()
//  11. Window.get_size()                   -> host window size
//  12. Viewport.get_final_transform()      -> stretch transform * global canvas transform
//
// Gate 2 (G2a) adds, as evidence only (a failure does not fail the query):
//
//  13. Viewport.get_default_canvas_item_texture_filter/_repeat() -> the root's texture defaults
//
// and the one write, Window.set_min_size(content_scale_size), made only under
// GRC_ROOT_SIZE=enforce-min-size (root_enforce_min_size). Since G1b2 these
// are the session's `viewport` object and its `host_*` / `content_scale_factor`
// blocks (render-stream.md "Session record").
//
// Gate 6 adds, for render-stream/6's `viewport`:
//
//  14. Viewport.get_oversampling()                      -> viewport.font_oversampling
//  15. Viewport.is_snap_2d_transforms_to_pixel_enabled() / _vertices_ -> viewport.snap_2d
//  16. Viewport.get_stretch_transform()                 -> evidence (root.json)
//
// (a failed read of 14-16 fails the query like any other step), and GRC_ROOT_SIZE=
// presentation:<W>x<H>, whose one write is Window.set_min_size(W, H) (root_set_min_size).
//
// Any failure (a null bind, a null or wrongly typed object, a null RID) still
// returns every value it could read, with zeros in place of the rest, and names
// the first failed step in `failed_step`. The caller turns that into the sticky
// `root-query-failed` capture failure (mirror_fail_root_query).
#ifndef GRC_RS_ROOT_QUERY_H
#define GRC_RS_ROOT_QUERY_H

#include <cmath>
#include <cstdint>
#include <string>

#include "rs2_snapshot.h"

namespace grc {
namespace rs {

bool project_render_thread_separate();

struct RootInfo {
  bool ok = false;
  std::string failed_step;  // e.g. "Viewport.get_world_2d"; empty when ok
  std::uint64_t viewport_rid = 0;
  std::uint64_t canvas_rid = 0;
  rs2::Xform canvas_xform = {0, 0, 0, 0, 0, 0};
  std::uint32_t canvas_cull_mask = 0;
  rs2::Rect4 visible_rect = rs2::kZeroRect;
  rs2::Color4 clear_color = {0, 0, 0, 0};

  // Gate 1 root geometry (zeros where a read failed).
  std::int32_t logical_size[2] = {0, 0};  // Window.content_scale_size
  std::int64_t content_scale_mode = 0;    // Window.ContentScaleMode
  std::int64_t content_scale_aspect = 0;  // Window.ContentScaleAspect
  std::int64_t content_scale_stretch = 0; // Window.ContentScaleStretch
  double content_scale_factor = 0.0;
  std::int32_t window_size[2] = {0, 0};   // Window.size
  rs2::Xform final_transform = {0, 0, 0, 0, 0, 0};

  // Gate 2 (G2a), evidence only: Viewport.get_default_canvas_item_texture_filter/_repeat on the
  // root, as the scene enums (filter 0 Nearest, 1 Linear, 2 Linear Mipmap, 3 Nearest Mipmap;
  // repeat 0 Disabled, 1 Enabled, 2 Mirror), -1 when the read failed (13).
  std::int64_t default_texture_filter = -1;
  std::int64_t default_texture_repeat = -1;

  // Gate 6 (G6b): 14-16.
  float font_oversampling = 0.0f;
  bool snap_2d_transforms = false;
  bool snap_2d_vertices = false;
  rs2::Xform stretch_transform = {0, 0, 0, 0, 0, 0};

  // The root Window object, borrowed for main-thread resize calls.
  void *window = nullptr;
};

// The visible size a `canvas_items` root presents `logical` in a `window`-sized window
// Godot 4.5.1's aspect rule
// (Window::_update_viewport_size, scene/main/window.cpp:1190-1250) in its own float32 arithmetic,
// floored. Only `keep_width`, `keep_height` and `expand` widen or heighten the visible rect past
// the logical size, and only when the window's aspect differs (Math::is_equal_approx); every
// other case (stretch `disabled`/`viewport`, aspect `ignore`/`keep`, an equal aspect, a zero
// size) is the logical size itself, as before.
inline void stretch_visible_size(std::int64_t mode, std::int64_t aspect,
                                 const std::int32_t logical[2], const std::int32_t window[2],
                                 float out[2]) {
  out[0] = static_cast<float>(logical[0]);
  out[1] = static_cast<float>(logical[1]);
  // Window.ContentScaleMode 1 = canvas_items; ContentScaleAspect 2 = keep_width,
  // 3 = keep_height, 4 = expand.
  if (mode != 1 || aspect < 2 || aspect > 4 || logical[0] <= 0 || logical[1] <= 0 ||
      window[0] <= 0 || window[1] <= 0) {
    return;
  }
  const float dw = static_cast<float>(logical[0]);
  const float dh = static_cast<float>(logical[1]);
  const float viewport_aspect = dw / dh;
  const float video_aspect = static_cast<float>(window[0]) / static_cast<float>(window[1]);
  // Math::is_equal_approx(float, float) (core/math/math_funcs.h).
  if (viewport_aspect == video_aspect) {
    return;
  }
  float tolerance = 0.00001f * (viewport_aspect < 0 ? -viewport_aspect : viewport_aspect);
  if (tolerance < 0.00001f) {
    tolerance = 0.00001f;
  }
  const float delta = viewport_aspect - video_aspect;
  if ((delta < 0 ? -delta : delta) < tolerance) {
    return;
  }
  if (viewport_aspect < video_aspect) {
    if (aspect == 3 || aspect == 4) {
      const volatile float wide = dh * video_aspect;  // one float32 rounding, as the engine's
      out[0] = std::floor(wide);
    }
  } else if (aspect == 2 || aspect == 4) {
    const volatile float tall = dw / video_aspect;
    out[1] = std::floor(tall);
  }
}

// host_size_status (render-stream/6, amended
// by PRES-A): match: window size == presentation size and visible rect size == the stretch's
// visible size for the presentation (stretch_visible_size: the logical size unless `expand`,
// `keep_width` or `keep_height` widen it); degenerate-visible: the visible rect size differs from
// it (layout input differs); degenerate-window: visible rect right, window size wrong (stretch
// differs). `presentation` is the policy's W x H under presentation:, the logical size otherwise.
inline rs2::HostSizeStatus host_size_status(const RootInfo &info,
                                            const std::int32_t presentation[2]) {
  float visible[2];
  stretch_visible_size(info.content_scale_mode, info.content_scale_aspect, info.logical_size,
                       presentation, visible);
  const float lw = visible[0];
  const float lh = visible[1];
  if (info.visible_rect[2] != lw || info.visible_rect[3] != lh) {
    return rs2::HostSizeStatus::DegenerateVisible;
  }
  if (info.window_size[0] != presentation[0] || info.window_size[1] != presentation[1]) {
    return rs2::HostSizeStatus::DegenerateWindow;
  }
  return rs2::HostSizeStatus::Match;
}
inline rs2::HostSizeStatus host_size_status(const RootInfo &info) {
  return host_size_status(info, info.logical_size);
}

// Spellings for evidence/root.json `stretch` (Window enums, scene/main/window.h).
const char *content_scale_mode_name(std::int64_t mode);
const char *content_scale_aspect_name(std::int64_t aspect);
const char *content_scale_stretch_name(std::int64_t stretch);

// The session's `viewport.stretch` from the Window enums: content_scale_mode
// 0 disabled / 1 canvas_items / 2 viewport; content_scale_aspect 0 ignore /
// 1 keep / 2 keep_width / 3 keep_height / 4 expand; content_scale_stretch
// 0 fractional / 1 integer. Returns false (leaving the RS-default value in
// place for that field) when a value is outside its enum.
inline bool stretch_from_window(const RootInfo &info, rs2::Stretch *out) {
  bool ok = true;
  switch (info.content_scale_mode) {
  case 0: out->mode = rs2::StretchMode::Disabled; break;
  case 1: out->mode = rs2::StretchMode::CanvasItems; break;
  case 2: out->mode = rs2::StretchMode::Viewport; break;
  default: ok = false; break;
  }
  switch (info.content_scale_aspect) {
  case 0: out->aspect = rs2::StretchAspect::Ignore; break;
  case 1: out->aspect = rs2::StretchAspect::Keep; break;
  case 2: out->aspect = rs2::StretchAspect::KeepWidth; break;
  case 3: out->aspect = rs2::StretchAspect::KeepHeight; break;
  case 4: out->aspect = rs2::StretchAspect::Expand; break;
  default: ok = false; break;
  }
  switch (info.content_scale_stretch) {
  case 0: out->scale_mode = rs2::ScaleMode::Fractional; break;
  case 1: out->scale_mode = rs2::ScaleMode::Integer; break;
  default: ok = false; break;
  }
  return ok;
}

// Fill the geometry and render settings carried in each session header.
inline bool fill_session_viewport(rs2::Session &session, const RootInfo &root,
                                  rs2::RootSizePolicy policy, const std::int32_t presentation[2],
                                  rs2::HostSizeStatus host_status) {
  auto &viewport = session.viewport;
  viewport.canvas_cull_mask = root.canvas_cull_mask;
  viewport.root_canvas = rs2::kRootCanvasId;
  viewport.logical_size = {root.logical_size[0], root.logical_size[1]};
  viewport.stretch = {};
  const bool stretch_ok = stretch_from_window(root, &viewport.stretch);
  viewport.root_size_policy = policy;
  viewport.presentation_size = {presentation[0], presentation[1]};
  viewport.host_size_status = host_status;
  viewport.host_window_size = {root.window_size[0], root.window_size[1]};
  // Use 1.0 when the oversampling query does not return a finite positive value.
  const float oversampling = root.font_oversampling;
  viewport.font_oversampling = std::isfinite(oversampling) && oversampling > 0.0f ? oversampling : 1.0f;
  viewport.snap_2d = {root.snap_2d_transforms, root.snap_2d_vertices};
  session.clear_color = root.clear_color;
  session.root_canvas_xform = root.canvas_xform;
  session.host_visible_rect = root.visible_rect;
  session.host_final_xform = root.final_transform;
  session.content_scale_factor = static_cast<float>(root.content_scale_factor);
  return stretch_ok;
}

// Runs the read-only queries on the main thread, after the engine singletons
// and the SceneTree exist (the library arms inside the fixture autoload's
// _enter_tree, which satisfies both).
RootInfo root_query_run();

// GRC_ROOT_SIZE=enforce-min-size: Window.set_min_size(info.logical_size) on the
// root window, so the min-size clamp (scene/main/window.cpp:1144-1152) gives a
// headless root the logical size. Returns false with `detail` when the call
// could not be made; whether it worked is read back by a second
// root_query_run().
bool root_enforce_min_size(const RootInfo &info, std::string *detail);

// GRC_ROOT_SIZE=presentation:<W>x<H> (G6b, Q3a): Window.set_min_size(W, H) on the root window.
// Under canvas_items the engine then computes the stretch, oversampling and StyleBoxFlat feather
// of a W x H window. Same contract as root_enforce_min_size.
bool root_set_min_size(const RootInfo &info, std::int32_t width, std::int32_t height,
                       std::string *detail);

// Check both setters before starting a resize. Write the minimum first so a shrink is allowed.
bool root_resize_available(const RootInfo &info, std::string *detail);
void root_set_size(const RootInfo &info, std::int32_t width, std::int32_t height);

// The process-frame index stays constant through the end-of-frame capture callback.
std::int64_t root_process_frame();

// LS3: Window.get_min_size on the root window, read at the arm so the disarm can restore it, and
// Window.set_min_size(W, H) with no validation (the restore writes back whatever was there,
// 0x0 included). False when the call could not be made.
bool root_get_min_size(void *window, std::int32_t out[2]);
bool root_write_min_size(void *window, std::int32_t width, std::int32_t height);

// Feeds a query result to the process-wide mirror: binds the root RIDs and
// canvas 1's transform, and records root-query-failed when !info.ok.
void root_query_apply(const RootInfo &info);

// canvas2d (render-stream.md "Canvas 2D"): how the host's renderer samples canvas textures whose
// filter uses mipmaps, from its project settings. Neither renderer biases canvas textures. The
// Compatibility renderer takes its anisotropy from the settings; the others fix it at 4. False
// when a setting cannot be read or is out of range.
bool canvas2d_sampling_run(bool compatibility, rs2::Canvas2dInfo *out);

}  // namespace rs
}  // namespace grc

#endif  // GRC_RS_ROOT_QUERY_H

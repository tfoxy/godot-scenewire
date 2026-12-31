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

#include "hooks_internal.h"

namespace grc {

namespace {
// Exact 4.5.1 signatures from servers/rendering_server.h, with the implicit
// `this` made explicit. A wrong signature would corrupt arguments, so each one
// names its source line. Default arguments do not exist at the ABI level; enums
// are passed as their 4-byte underlying integer; `const T &` is a pointer.
//
// --- gate -1 (required) ------------------------------------------------------
//
//   1581: virtual void canvas_item_add_rect(RID, const Rect2 &, const Color &, bool) = 0;
using FnAddRect = void (*)(void *, RID, const Rect2 *, const Color *, bool);
//   1583: virtual void canvas_item_add_texture_rect(RID, const Rect2 &, RID, bool,
//                                                   const Color &, bool) = 0;
using FnAddTextureRect = void (*)(void *, RID, const Rect2 *, RID, bool, const Color *, bool);
//   1584: virtual void canvas_item_add_texture_rect_region(RID, const Rect2 &, RID,
//                                                          const Rect2 &, const Color &, bool,
//                                                          bool) = 0;
using FnAddTextureRectRegion = void (*)(void *, RID, const Rect2 *, RID, const Rect2 *,
                                        const Color *, bool, bool);
//   1585: virtual void canvas_item_add_msdf_texture_rect_region(RID, const Rect2 &, RID,
//                                                               const Rect2 &, const Color &,
//                                                               int, float, float) = 0;
using FnAddMsdfTextureRectRegion = void (*)(void *, RID, const Rect2 *, RID, const Rect2 *,
                                            const Color *, int, float, float);
//   1589: virtual void canvas_item_add_polygon(RID, const Vector<Point2> &, const Vector<Color> &,
//                                              const Vector<Point2> &, RID) = 0;
using FnAddPolygon = void (*)(void *, RID, const Vector<Point2> *, const Vector<Color> *,
                              const Vector<Point2> *, RID);
//   virtual void canvas_item_set_canvas_group_mode(RID p_item, CanvasGroupMode p_mode,
//       float p_clear_margin = 5.0, bool p_fit_empty = false, float p_fit_margin = 0.0,
//       bool p_blur_mipmaps = false) = 0;
//   canvas_item_set_copy_to_backbuffer has the same signature as FnSetCustomRect.
using FnSetCanvasGroupMode = void (*)(void *, RID, int32_t, float, bool, float, bool);
//
// --- after gate -1 (optional) ------------------------------------------------
//
//   1590: virtual void canvas_item_add_triangle_array(RID, const Vector<int> &,
//             const Vector<Point2> &, const Vector<Color> &, const Vector<Point2> &,
//             const Vector<int> &, const Vector<float> &, RID, int) = 0;
using FnAddTriangleArray = void (*)(void *, RID, const Vector<int32_t> *, const Vector<Point2> *,
                                    const Vector<Color> *, const Vector<Point2> *,
                                    const Vector<int32_t> *, const Vector<float> *, RID, int);
//   1591: virtual void canvas_item_add_mesh(RID, const RID &, const Transform2D &, const Color &,
//                                           RID) = 0;   (the mesh RID is by REFERENCE)
using FnAddMesh = void (*)(void *, RID, const RID *, const Transform2D *, const Color *, RID);
//   1592: virtual void canvas_item_add_multimesh(RID, RID, RID) = 0;
using FnAddMultimesh = void (*)(void *, RID, RID, RID);
//   1587: virtual void canvas_item_add_nine_patch(RID, const Rect2 &, const Rect2 &, RID,
//             const Vector2 &, const Vector2 &, NinePatchAxisMode, NinePatchAxisMode, bool,
//             const Color &) = 0;
using FnAddNinePatch = void (*)(void *, RID, const Rect2 *, const Rect2 *, RID, const Vector2 *,
                                const Vector2 *, int32_t, int32_t, bool, const Color *);
//   1588: virtual void canvas_item_add_primitive(RID, const Vector<Point2> &,
//             const Vector<Color> &, const Vector<Point2> &, RID) = 0;
using FnAddPrimitive = void (*)(void *, RID, const Vector<Point2> *, const Vector<Color> *,
                                const Vector<Point2> *, RID);
//   1578: virtual void canvas_item_add_line(RID, const Point2 &, const Point2 &, const Color &,
//                                           float, bool) = 0;
using FnAddLine = void (*)(void *, RID, const Point2 *, const Point2 *, const Color *, float, bool);
//   1579: virtual void canvas_item_add_polyline(RID, const Vector<Point2> &,
//                                               const Vector<Color> &, float, bool) = 0;
using FnAddPolyline = void (*)(void *, RID, const Vector<Point2> *, const Vector<Color> *, float,
                               bool);
//   1582: virtual void canvas_item_add_circle(RID, const Point2 &, float, const Color &,
//                                             bool) = 0;
using FnAddCircle = void (*)(void *, RID, const Point2 *, float, const Color *, bool);
//   1594: virtual void canvas_item_add_set_transform(RID, const Transform2D &) = 0;
//   1561: virtual void canvas_item_set_transform(RID, const Transform2D &) = 0;
using FnItemTransform = void (*)(void *, RID, const Transform2D *);
//   1564: virtual void canvas_item_set_custom_rect(RID p_item, bool p_custom_rect,
//                                                  const Rect2 &p_rect = Rect2()) = 0;
using FnSetCustomRect = void (*)(void *, RID, bool, const Rect2 *);
//   1586: virtual void canvas_item_add_lcd_texture_rect_region(RID p_item, const Rect2 &p_rect,
//             RID p_texture, const Rect2 &p_src_rect, const Color &p_modulate = Color(1, 1, 1)) = 0;
using FnAddLcdTextureRectRegion = void (*)(void *, RID, const Rect2 *, RID, const Rect2 *,
                                           const Color *);
//    431: virtual void mesh_surface_update_skin_region(RID, int, int, const Vector<uint8_t> &) = 0;
//    432: virtual void mesh_surface_update_index_region(RID, int, int, const Vector<uint8_t> &) = 0;
//         (FnMeshUpdateRegion: the same ABI as the vertex/attribute region updates)
//    449: virtual void mesh_surface_remove(RID, int) = 0;
//         (FnRidInt: the same ABI as canvas_item_set_z_index / canvas_item_set_draw_index)
//   1580: virtual void canvas_item_add_multiline(RID, const Vector<Point2> &, const Vector<Color> &,
//             float = -1.0, bool = false) = 0;
//         (FnAddPolyline: the same ABI as canvas_item_add_polyline)
//   1593: virtual void canvas_item_add_particles(RID, RID, RID) = 0;
//         (FnAddMultimesh: the same ABI as canvas_item_add_multimesh)
//   1596: virtual void canvas_item_add_animation_slice(RID, double, double, double, double) = 0;
using FnAddAnimationSlice = void (*)(void *, RID, double, double, double, double);

// --- capture storage ---------------------------------------------------------

constexpr size_t kMaxRects = 64;
constexpr size_t kMaxPolygons = 16;
constexpr size_t kMaxPolygonPoints = 64;

// Copies at most kMaxElements elements of an engine Vector and returns its full size.
template <typename T>
int64_t copy_head(const Vector<T> *vector, std::vector<T> *out) {
  if (vector == nullptr) {
    return 0;
  }
  const int64_t total = vector->size();
  const int64_t limit = total < static_cast<int64_t>(kMaxElements)
                            ? total
                            : static_cast<int64_t>(kMaxElements);
  if (limit > 0) {
    out->assign(vector->ptr(), vector->ptr() + limit);
  }
  return total;
}

// --- the render-stream mirror tap ---------------------------------------------
//
// With no stream (mirror disabled) every tap is one atomic load, and the hooks
// behave exactly as at gate -1. The tap never blocks or alters the forwarded
// call.

rs2::Rect4 to_rect(const Rect2 &r) { return {r.position.x, r.position.y, r.size.x, r.size.y}; }

std::vector<rs2::Point2> whole_points(const Vector<Point2> *vector) {
  std::vector<rs2::Point2> out;
  if (vector == nullptr) {
    return out;
  }
  const int64_t n = vector->size();
  out.reserve(static_cast<size_t>(n > 0 ? n : 0));
  for (int64_t i = 0; i < n; ++i) {
    out.push_back(to_point(vector->ptr()[i]));
  }
  return out;
}

std::vector<rs2::Color4> whole_colors(const Vector<Color> *vector) {
  std::vector<rs2::Color4> out;
  if (vector == nullptr) {
    return out;
  }
  const int64_t n = vector->size();
  out.reserve(static_cast<size_t>(n > 0 ? n : 0));
  for (int64_t i = 0; i < n; ++i) {
    out.push_back(to_color(vector->ptr()[i]));
  }
  return out;
}

std::vector<int32_t> whole_ints(const Vector<int32_t> *vector) {
  std::vector<int32_t> out;
  if (vector != nullptr && vector->size() > 0) {
    out.assign(vector->ptr(), vector->ptr() + vector->size());
  }
  return out;
}

bool same_rect_capture(const RectCapture &a, const RectCapture &b) {
  return a.item == b.item && a.antialiased == b.antialiased &&
         std::memcmp(&a.rect, &b.rect, sizeof(Rect2)) == 0 &&
         std::memcmp(&a.color, &b.color, sizeof(Color)) == 0;
}
}  // namespace

namespace hooks_impl {

rs::TapContext tap_context() {
  rs::TapContext ctx;
  ctx.frame = current_frame();
  // HC6: the time is a line field only; with the hook log's lines off nothing reads it. (A context
  // taken before the log starts formats t_us 0 either way: its time precedes t0.)
  ctx.t_ns = rs::resource_log().wants_lines() ? now_ns() : 0;
  ctx.main_thread = std::this_thread::get_id() == g_main_thread;
  // VS5: the publish path's lines carry the publishing frame (hooks_set_log_frame).
  if (ctx.main_thread) {
    const uint64_t log_frame = g_log_frame.load(std::memory_order_relaxed);
    if (log_frame != 0) ctx.frame = log_frame;
  }
  return ctx;
}

void test_arm_access() {
  // Only the admission probe reads the test counter/TLS depth. Standby flag queries are safe;
  // a TLS-denied invocation never proceeds to the active arm's mirror or log.
  if (g_test_admission_delay_ms.load(std::memory_order_relaxed) != 0 &&
      std::this_thread::get_id() != g_main_thread && !t_offmain_standby &&
      t_test_counted_depth == 0 && (rs::mirror_enabled() || rs::resource_log().active())) {
    g_test_uncounted_accesses.fetch_add(1, std::memory_order_relaxed);
  }
}
}  // namespace hooks_impl

namespace {

// Whether a draw may first try to record with the resources the mirror knows, and materialize only
// after a miss. materialize() returns at once for a known RID, so the order is not observable,
// except through its test delay, which must see every reference.
bool known_first() {
  return streaming() && g_test_materialize_delay_ms.load(std::memory_order_relaxed) == 0;
}

// --- gate -1 hooks -----------------------------------------------------------

GRC_HOOK_INLINE void record_add_rect(RID item, const Rect2 *rect, const Color *color, bool antialiased) {
  if (g_validation_logs && rect != nullptr && color != nullptr) {
    RectCapture capture = {item.id, *rect, *color, antialiased};
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_rects.size() < kMaxRects) {
      bool seen = false;
      for (const RectCapture &existing : g_rects) {
        if (same_rect_capture(existing, capture)) {
          seen = true;
          break;
        }
      }
      if (!seen) {
        g_rects.push_back(capture);
      }
    }
  }
  if (streaming() && rect != nullptr && color != nullptr) {
    mirror().add_rect(item.id, to_rect(*rect), to_color(*color), antialiased, current_frame());
  }
}

void hook_add_rect(void *self, RID item, const Rect2 *rect, const Color *color, bool antialiased) {
  OffmainGuard inflight;

  bump(kAddRect);
  record_add_rect(item, rect, color, antialiased);
  original<FnAddRect>(kAddRect)(self, item, rect, color, antialiased);
}

void hook_add_rect_no_aa(void *self, RID item, const Rect2 *rect, const Color *color) {
  OffmainGuard inflight;

  bump(kAddRect);
  record_add_rect(item, rect, color, false);
  original<decltype(&hook_add_rect_no_aa)>(kAddRect)(self, item, rect, color);
}

void hook_add_texture_rect(void *self, RID item, const Rect2 *rect, RID texture, bool tile,
                           const Color *modulate, bool transpose) {
  OffmainGuard inflight;

  bump(kAddTextureRect);
  const bool valid = rect != nullptr && modulate != nullptr;
  // A mirror tap: the raw arguments, flips included.
  const auto tap = [&](bool known_only) {
    return mirror().add_texture_rect(item.id, to_rect(*rect), texture.id, tile,
                                     to_color(*modulate), transpose, current_frame(), known_only);
  };
  if (!valid || !known_first() || !tap(true)) {
    rs::materialize(texture.id, rs::RefKind::Texture, rs::TextureProof::Unknown, item.id);
    if (streaming() && valid) {
      tap(false);
    }
  }
  if (rect != nullptr && modulate != nullptr) {
    // Full capture: the raw arguments,
    // negative sizes (flips) included.
    TextureRectKey key;
    zero(&key);
    key.item = item.id;
    key.rect = *rect;
    key.texture = texture.id;
    key.modulate = *modulate;
    key.tile = tile;
    key.transpose = transpose;
    log_entry(&g_texture_rects, pod(key));
  }
  original<FnAddTextureRect>(kAddTextureRect)(self, item, rect, texture, tile, modulate,
                                              transpose);
}

void hook_add_texture_rect_region(void *self, RID item, const Rect2 *rect, RID texture,
                                  const Rect2 *source, const Color *modulate, bool transpose,
                                  bool clip_uv) {
  OffmainGuard inflight;

  bump(kAddTextureRectRegion);
  const bool valid = rect != nullptr && source != nullptr && modulate != nullptr;
  const auto tap = [&](bool known_only) {
    return mirror().add_texture_rect_region(item.id, to_rect(*rect), texture.id, to_rect(*source),
                                            to_color(*modulate), transpose, clip_uv,
                                            current_frame(), known_only);
  };
  if (!valid || !known_first() || !tap(true)) {
    rs::materialize(texture.id, rs::RefKind::Texture, rs::TextureProof::Unknown, item.id);
    if (streaming() && valid) {
      tap(false);
    }
  }
  if (rect != nullptr && source != nullptr && modulate != nullptr) {
    TextureRectRegionKey key;
    zero(&key);
    key.item = item.id;
    key.rect = *rect;
    key.texture = texture.id;
    key.source = *source;
    key.modulate = *modulate;
    key.transpose = transpose;
    key.clip_uv = clip_uv;
    log_entry(&g_texture_rect_regions, pod(key));
  }
  original<FnAddTextureRectRegion>(kAddTextureRectRegion)(self, item, rect, texture, source,
                                                          modulate, transpose, clip_uv);
}

void hook_add_msdf_texture_rect_region(void *self, RID item, const Rect2 *rect, RID texture,
                                       const Rect2 *source, const Color *modulate,
                                       int outline_size, float px_range, float scale) {
  OffmainGuard inflight;

  bump(kAddMsdfTextureRectRegion);
  const bool valid = rect != nullptr && source != nullptr && modulate != nullptr;
  // the /3 command, no longer a typed refusal.
  const auto tap = [&](bool known_only) {
    return mirror().add_msdf_texture_rect_region(item.id, to_rect(*rect), texture.id,
                                                 to_rect(*source), to_color(*modulate),
                                                 outline_size, px_range, scale, current_frame(),
                                                 known_only);
  };
  if (!valid || !known_first() || !tap(true)) {
    rs::materialize(texture.id, rs::RefKind::Texture, rs::TextureProof::Unknown, item.id);
    if (streaming() && valid) {
      tap(false);
    }
  }
  if (rect != nullptr && source != nullptr && modulate != nullptr) {
    MsdfRectKey key;
    zero(&key);
    key.item = item.id;
    key.rect = *rect;
    key.texture = texture.id;
    key.source = *source;
    key.modulate = *modulate;
    key.outline_size = outline_size;
    key.px_range = px_range;
    key.scale = scale;
    log_entry(&g_msdf_rects, pod(key));
  }
  original<FnAddMsdfTextureRectRegion>(kAddMsdfTextureRectRegion)(
      self, item, rect, texture, source, modulate, outline_size, px_range, scale);
}

void hook_add_polygon(void *self, RID item, const Vector<Point2> *points,
                      const Vector<Color> *colors, const Vector<Point2> *uvs, RID texture) {
  OffmainGuard inflight;

  bump(kAddPolygon);
  rs::materialize(texture.id, rs::RefKind::Texture, rs::TextureProof::Unknown, item.id);
  if (streaming()) {
    mirror().add_primitive(item.id, whole_points(points), whole_colors(colors), whole_points(uvs),
                           texture.id, /*polygon=*/true, current_frame());
  }
  if (g_validation_logs) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_polygons.size() < kMaxPolygons) {
      PolygonCapture capture;
      capture.item = item.id;
      capture.texture = texture.id;
      capture.points_total = points != nullptr ? points->size() : 0;
      capture.colors_total = colors != nullptr ? colors->size() : 0;
      capture.uvs_count = uvs != nullptr ? uvs->size() : 0;
      const int64_t point_limit = capture.points_total < static_cast<int64_t>(kMaxPolygonPoints)
                                      ? capture.points_total
                                      : static_cast<int64_t>(kMaxPolygonPoints);
      for (int64_t i = 0; i < point_limit; ++i) {
        capture.points.push_back(points->ptr()[i]);
      }
      const int64_t color_limit = capture.colors_total < static_cast<int64_t>(kMaxPolygonPoints)
                                      ? capture.colors_total
                                      : static_cast<int64_t>(kMaxPolygonPoints);
      for (int64_t i = 0; i < color_limit; ++i) {
        capture.colors.push_back(colors->ptr()[i]);
      }
      g_polygons.push_back(capture);
    }
  }
  original<FnAddPolygon>(kAddPolygon)(self, item, points, colors, uvs, texture);
}

// --- optional hooks ----------------------------------------------------------

void hook_add_triangle_array(void *self, RID item, const Vector<int32_t> *indices,
                             const Vector<Point2> *points, const Vector<Color> *colors,
                             const Vector<Point2> *uvs, const Vector<int32_t> *bones,
                             const Vector<float> *weights, RID texture, int count) {
  OffmainGuard inflight;

  bump(kAddTriangleArray);
  rs::materialize(texture.id, rs::RefKind::Texture, rs::TextureProof::Unknown, item.id);
  if (streaming()) {
    const bool skinned =
        (bones != nullptr && bones->size() > 0) || (weights != nullptr && weights->size() > 0);
    mirror().add_triangle_array(item.id, skinned ? std::vector<int32_t>() : whole_ints(indices),
                                skinned ? std::vector<rs2::Point2>() : whole_points(points),
                                skinned ? std::vector<rs2::Color4>() : whole_colors(colors),
                                skinned ? std::vector<rs2::Point2>() : whole_points(uvs), skinned,
                                texture.id, count, current_frame());
  }
  if (g_validation_logs) {
    GeometryEntry entry;
    entry.item = item.id;
    entry.indices_total = copy_head(indices, &entry.indices);
    entry.points_total = copy_head(points, &entry.points);
    entry.colors_total = copy_head(colors, &entry.colors);
    entry.uvs_total = copy_head(uvs, &entry.uvs);
    entry.bones_total = bones != nullptr ? bones->size() : 0;
    entry.weights_total = weights != nullptr ? weights->size() : 0;
    entry.texture = texture.id;
    entry.count = count;
    log_entry(&g_triangle_arrays, std::move(entry));
  }
  original<FnAddTriangleArray>(kAddTriangleArray)(self, item, indices, points, colors, uvs, bones,
                                                  weights, texture, count);
}

void hook_add_mesh(void *self, RID item, const RID *mesh, const Transform2D *transform,
                   const Color *modulate, RID texture) {
  OffmainGuard inflight;

  bump(kAddMesh);
  const bool valid = mesh != nullptr && transform != nullptr && modulate != nullptr;
  // The /4 add_mesh (render-stream.md "Draw commands") command, naming the
  // mirror's mesh table entry (an unknown mesh RID becomes `unsupported`/`unknown-mesh`).
  const auto tap = [&](bool known_only) {
    return mirror().add_mesh(item.id, mesh->id, to_xform(*transform), to_color(*modulate),
                             texture.id, current_frame(), known_only);
  };
  if (!valid || !known_first() || !tap(true)) {
    if (mesh != nullptr) {
      // G8r: a pre-arm mesh is adopted at first reference
      rs::materialize(mesh->id, rs::RefKind::Mesh);
    }
    rs::materialize(texture.id, rs::RefKind::Texture, rs::TextureProof::Unknown, item.id);
    if (streaming()) {
      if (valid) {
        tap(false);
      } else {
        tap_unsupported(item, "canvas_item_add_mesh");
      }
    }
  }
  if (mesh != nullptr && transform != nullptr && modulate != nullptr) {
    AddMeshKey key;
    zero(&key);
    key.item = item.id;
    key.mesh = mesh->id;
    key.transform = *transform;
    key.modulate = *modulate;
    key.texture = texture.id;
    log_entry(&g_add_meshes, pod(key));
  }
  original<FnAddMesh>(kAddMesh)(self, item, mesh, transform, modulate, texture);
}

void hook_add_multimesh(void *self, RID item, RID mesh, RID texture) {
  OffmainGuard inflight;

  bump(kAddMultimesh);
  if (g_multimesh_hooked) {
    // PM1 rule 7: /11's add_multimesh, naming the mirror's multimesh entry (an unknown RID
    // becomes `unsupported`/`unknown-multimesh`).
    rs::materialize(mesh.id, rs::RefKind::Multimesh);  // PM9/LAR2: a pre-arm multimesh, adopted at first reference
    rs::materialize(texture.id, rs::RefKind::Texture, rs::TextureProof::Unknown, item.id);
    if (streaming()) {
      mirror().add_multimesh(item.id, mesh.id, texture.id, current_frame());
    }
  } else {
    tap_unsupported(item, "canvas_item_add_multimesh");
  }
  log_entry(&g_add_multimeshes, rids(item.id, mesh.id, texture.id));
  original<FnAddMultimesh>(kAddMultimesh)(self, item, mesh, texture);
}

void hook_add_nine_patch(void *self, RID item, const Rect2 *rect, const Rect2 *source,
                         RID texture, const Vector2 *topleft, const Vector2 *bottomright,
                         int32_t x_axis_mode, int32_t y_axis_mode, bool draw_center,
                         const Color *modulate) {
  OffmainGuard inflight;

  bump(kAddNinePatch);
  rs::materialize(texture.id, rs::RefKind::Texture, rs::TextureProof::Unknown, item.id);
  if (streaming() && rect != nullptr && source != nullptr && topleft != nullptr &&
      bottomright != nullptr && modulate != nullptr) {
    mirror().add_nine_patch(item.id, to_rect(*rect), to_rect(*source), texture.id,
                            to_point(*topleft), to_point(*bottomright), x_axis_mode, y_axis_mode,
                            draw_center, to_color(*modulate), current_frame());
  }
  if (rect != nullptr && source != nullptr && topleft != nullptr && bottomright != nullptr &&
      modulate != nullptr) {
    NinePatchKey key;
    zero(&key);
    key.item = item.id;
    key.rect = *rect;
    key.source = *source;
    key.texture = texture.id;
    key.topleft = *topleft;
    key.bottomright = *bottomright;
    key.x_axis_mode = x_axis_mode;
    key.y_axis_mode = y_axis_mode;
    key.modulate = *modulate;
    key.draw_center = draw_center;
    log_entry(&g_nine_patches, pod(key));
  }
  original<FnAddNinePatch>(kAddNinePatch)(self, item, rect, source, texture, topleft, bottomright,
                                          x_axis_mode, y_axis_mode, draw_center, modulate);
}

void hook_add_primitive(void *self, RID item, const Vector<Point2> *points,
                        const Vector<Color> *colors, const Vector<Point2> *uvs, RID texture) {
  OffmainGuard inflight;

  bump(kAddPrimitive);
  rs::materialize(texture.id, rs::RefKind::Texture, rs::TextureProof::Unknown, item.id);
  if (streaming()) {
    mirror().add_primitive(item.id, whole_points(points), whole_colors(colors), whole_points(uvs),
                           texture.id, /*polygon=*/false, current_frame());
  }
  if (g_validation_logs) {
    GeometryEntry entry;
    entry.item = item.id;
    entry.points_total = copy_head(points, &entry.points);
    entry.colors_total = copy_head(colors, &entry.colors);
    entry.uvs_total = copy_head(uvs, &entry.uvs);
    entry.texture = texture.id;
    log_entry(&g_primitives, std::move(entry));
  }
  original<FnAddPrimitive>(kAddPrimitive)(self, item, points, colors, uvs, texture);
}

void hook_add_line(void *self, RID item, const Point2 *from, const Point2 *to, const Color *color,
                   float width, bool antialiased) {
  OffmainGuard inflight;

  bump(kAddLine);
  if (streaming() && from != nullptr && to != nullptr && color != nullptr) {
    mirror().add_line(item.id, to_point(*from), to_point(*to), to_color(*color), width,
                      antialiased, current_frame());
  }
  if (from != nullptr && to != nullptr && color != nullptr) {
    LineKey key;
    zero(&key);
    key.item = item.id;
    key.from = *from;
    key.to = *to;
    key.color = *color;
    key.width = width;
    key.antialiased = antialiased;
    log_entry(&g_lines, pod(key));
  }
  original<FnAddLine>(kAddLine)(self, item, from, to, color, width, antialiased);
}

void hook_add_polyline(void *self, RID item, const Vector<Point2> *points,
                       const Vector<Color> *colors, float width, bool antialiased) {
  OffmainGuard inflight;

  bump(kAddPolyline);
  if (streaming()) {
    mirror().add_polyline(item.id, whole_points(points), whole_colors(colors), width, antialiased,
                          /*multiline=*/false, current_frame());
  }
  if (g_validation_logs) {
    GeometryEntry entry;
    entry.item = item.id;
    entry.points_total = copy_head(points, &entry.points);
    entry.colors_total = copy_head(colors, &entry.colors);
    entry.width = width;
    entry.antialiased = antialiased;
    log_entry(&g_polylines, std::move(entry));
  }
  original<FnAddPolyline>(kAddPolyline)(self, item, points, colors, width, antialiased);
}

GRC_HOOK_INLINE void record_add_circle(RID item, const Point2 *position, float radius,
                     const Color *color, bool antialiased) {
  if (streaming() && position != nullptr && color != nullptr) {
    mirror().add_circle(item.id, to_point(*position), radius, to_color(*color), antialiased,
                        current_frame());
  }
  if (position != nullptr && color != nullptr) {
    CircleKey key;
    zero(&key);
    key.item = item.id;
    key.position = *position;
    key.radius = radius;
    key.color = *color;
    key.antialiased = antialiased;
    log_entry(&g_circles, pod(key));
  }
}

void hook_add_circle(void *self, RID item, const Point2 *position, float radius,
                     const Color *color, bool antialiased) {
  OffmainGuard inflight;

  bump(kAddCircle);
  record_add_circle(item, position, radius, color, antialiased);
  original<FnAddCircle>(kAddCircle)(self, item, position, radius, color, antialiased);
}

void hook_add_circle_no_aa(void *self, RID item, const Point2 *position, float radius,
                     const Color *color) {
  OffmainGuard inflight;

  bump(kAddCircle);
  record_add_circle(item, position, radius, color, false);
  original<decltype(&hook_add_circle_no_aa)>(kAddCircle)(self, item, position, radius, color);
}

PodEntry<ItemTransformKey> item_transform(RID item, const Transform2D &transform) {
  ItemTransformKey key;
  zero(&key);
  key.item = item.id;
  key.transform = transform;
  return pod(key);
}

void hook_add_set_transform(void *self, RID item, const Transform2D *transform) {
  OffmainGuard inflight;

  bump(kAddSetTransform);
  if (streaming() && transform != nullptr) {
    mirror().add_set_transform(item.id, to_xform(*transform), current_frame());
  }
  if (transform != nullptr) {
    log_entry(&g_add_set_transforms, item_transform(item, *transform));
  }
  original<FnItemTransform>(kAddSetTransform)(self, item, transform);
}

void hook_set_transform(void *self, RID item, const Transform2D *transform) {
  OffmainGuard inflight;

  bump(kSetTransform);
  if (transform != nullptr) {
    log_entry(&g_set_transforms, item_transform(item, *transform));
    if (streaming()) {
      mirror().set_transform(item.id, to_xform(*transform), current_frame());
    }
  }
  original<FnItemTransform>(kSetTransform)(self, item, transform);
}

void hook_set_modulate(void *self, RID item, const Color *color) {
  OffmainGuard inflight;

  bump(kSetModulate);
  if (color != nullptr) {
    ItemColorKey key;
    zero(&key);
    key.item = item.id;
    key.color = *color;
    log_entry(&g_set_modulates, pod(key));
    if (streaming()) {
      mirror().set_modulate(item.id, to_color(*color), current_frame());
    }
  }
  original<FnSetModulate>(kSetModulate)(self, item, color);
}

RID hook_canvas_item_create(void *self) {
  OffmainGuard inflight;

  bump(kCanvasItemCreate);
  const RID result = original<FnCreate>(kCanvasItemCreate)(self);
  log_entry(&g_canvas_item_creates, rids(result.id));
  if (streaming()) {
    mirror().canvas_item_create(result.id, current_frame());
  }
  return result;
}

void hook_canvas_item_clear(void *self, RID item) {
  OffmainGuard inflight;

  bump(kCanvasItemClear);
  log_entry(&g_canvas_item_clears, rids(item.id));
  if (streaming()) {
    mirror().clear(item.id, current_frame());
  }
  original<FnRidOnly>(kCanvasItemClear)(self, item);
}

void hook_set_material(void *self, RID item, RID material) {
  OffmainGuard inflight;

  bump(kSetMaterial);
  log_entry(&g_set_materials, rids(item.id, material.id));
  if (streaming() && mirror().set_material(item.id, material.id, current_frame()) &&
      rs::registry_on() && rs::materialize(material.id, rs::RefKind::Material)) {
    // LAR3 (R4): a registered material, adopted here; the item now names a known one.
    mirror().set_material(item.id, material.id, current_frame());
  }
  // Logged for the material census alongside calibrator 8's own taps;
  // the mirror keeps it as the item's `material` field.
  // HC6: the log keeps no registry for this call, so with its lines off there is nothing to do.
#if SCENEWIRE_DEV_PATHS
  if (log_active() && resources().wants_lines()) {
    resources().canvas_item_set_material(tap_context(), item.id, material.id);
  }
#endif
  original<FnSetMaterial>(kSetMaterial)(self, item, material);
}

// canvas_item_add_multiline: draw_multiline and draw_dashed_line's dashes (ci.cpp:697-731,
// :771-784) reach this hook, which was unhooked before calibrator 7 and silently dropped both
// (rs-gate5-geometry-engine-facts). Typed unsupported until /4; since G5d the /4 add_multiline
// command (whole arrays); counters.json is truncated like every other optional geometry op.
GRC_HOOK_INLINE void record_add_multiline(RID item, const Vector<Point2> *points,
                        const Vector<Color> *colors, float width, bool antialiased) {
  if (streaming()) {
    mirror().add_polyline(item.id, whole_points(points), whole_colors(colors), width, antialiased,
                          /*multiline=*/true, current_frame());
  }
  if (g_validation_logs) {
    GeometryEntry entry;
    entry.item = item.id;
    entry.points_total = copy_head(points, &entry.points);
    entry.colors_total = copy_head(colors, &entry.colors);
    entry.width = width;
    entry.antialiased = antialiased;
    log_entry(&g_multilines, std::move(entry));
  }
}

void hook_add_multiline(void *self, RID item, const Vector<Point2> *points,
                        const Vector<Color> *colors, float width, bool antialiased) {
  OffmainGuard inflight;

  bump(kAddMultiline);
  record_add_multiline(item, points, colors, width, antialiased);
  original<FnAddPolyline>(kAddMultiline)(self, item, points, colors, width, antialiased);
}

void hook_add_multiline_no_aa(void *self, RID item, const Vector<Point2> *points,
                        const Vector<Color> *colors, float width) {
  OffmainGuard inflight;

  bump(kAddMultiline);
  record_add_multiline(item, points, colors, width, false);
  original<decltype(&hook_add_multiline_no_aa)>(kAddMultiline)(self, item, points, colors, width);
}

void hook_add_particles(void *self, RID item, RID particles, RID texture) {
  OffmainGuard inflight;

  bump(kAddParticles);
  if (g_particles_hooked) {
    // PM5 ("The command"): /12's add_particles, naming the mirror's emitter (an unknown RID
    // becomes `unsupported`/`unknown-particles`).
    rs::materialize(texture.id, rs::RefKind::Texture, rs::TextureProof::Unknown, item.id);
    rs::materialize(particles.id, rs::RefKind::Particles);  // PM7, LAR5: a pre-arm emitter, from the registry
    if (streaming()) {
      mirror().add_particles(item.id, particles.id, texture.id, current_frame());
    }
  } else {
    tap_unsupported(item, "canvas_item_add_particles");
  }
  log_entry(&g_add_particles, rids(item.id, particles.id, texture.id));
  original<FnAddMultimesh>(kAddParticles)(self, item, particles, texture);
}

void hook_add_animation_slice(void *self, RID item, double animation_length, double slice_begin,
                              double slice_end, double offset) {
  OffmainGuard inflight;

  bump(kAddAnimationSlice);
  tap_unsupported(item, "canvas_item_add_animation_slice");
  AnimationSliceKey key;
  zero(&key);
  key.item = item.id;
  key.animation_length = static_cast<float>(animation_length);
  key.slice_begin = static_cast<float>(slice_begin);
  key.slice_end = static_cast<float>(slice_end);
  key.offset = static_cast<float>(offset);
  log_entry(&g_animation_slices, pod(key));
  original<FnAddAnimationSlice>(kAddAnimationSlice)(self, item, animation_length, slice_begin,
                                                    slice_end, offset);
}

// canvas_item_attach_skeleton: a null skeleton (Polygon2D's per-draw call, D1d) is free and
// leaves no trace; a non-null one is reported in Snapshot::unsupported only, as a non-null
// material is (D2, D16).
void hook_attach_skeleton(void *self, RID item, RID skeleton) {
  OffmainGuard inflight;

  bump(kAttachSkeleton);
  log_entry(&g_attach_skeletons, rids(item.id, skeleton.id));
  if (streaming()) {
    mirror().attach_skeleton(item.id, skeleton.id, current_frame());
  }
  original<FnSetMaterial>(kAttachSkeleton)(self, item, skeleton);
}

void hook_set_parent(void *self, RID item, RID parent) {
  OffmainGuard inflight;

  bump(kSetParent);
  log_entry(&g_set_parents, rids(item.id, parent.id));
  if (streaming()) {
    mirror().set_parent(item.id, parent.id, current_frame());
  }
  original<FnSetMaterial>(kSetParent)(self, item, parent);
}

void hook_set_visible(void *self, RID item, bool visible) {
  OffmainGuard inflight;

  bump(kSetVisible);
  log_entry(&g_set_visibles, item_value(item, visible ? 1 : 0));
  if (streaming()) {
    mirror().set_visible(item.id, visible, current_frame());
  }
  original<FnRidBool>(kSetVisible)(self, item, visible);
}

void hook_set_clip(void *self, RID item, bool clip) {
  OffmainGuard inflight;

  bump(kSetClip);
  log_entry(&g_set_clips, item_value(item, clip ? 1 : 0));
  if (streaming()) {
    mirror().set_clip(item.id, clip, current_frame());
  }
  original<FnRidBool>(kSetClip)(self, item, clip);
}

void hook_set_canvas_group_mode(void *self, RID item, int32_t mode, float clear_margin,
                                bool fit_empty, float fit_margin, bool blur_mipmaps) {
  OffmainGuard inflight;

  bump(kSetCanvasGroupMode);
  original<FnSetCanvasGroupMode>(kSetCanvasGroupMode)(self, item, mode, clear_margin, fit_empty,
                                                      fit_margin, blur_mipmaps);
  if (mode < 0 || mode > 3) {
    g_canvas_group_mode_invalid.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  if (streaming()) {
    mirror().set_canvas_group_mode(item.id, mode, clear_margin, fit_empty, fit_margin,
                                   blur_mipmaps, current_frame());
  }
}

void hook_set_copy_to_backbuffer(void *self, RID item, bool enable, const Rect2 *rect) {
  OffmainGuard inflight;

  bump(kSetCopyToBackbuffer);
  original<FnSetCustomRect>(kSetCopyToBackbuffer)(self, item, enable, rect);
  if (streaming()) {
    const rs2::Rect4 wire = rect != nullptr ? to_rect(*rect) : rs2::kZeroRect;
    mirror().set_copy_to_backbuffer(item.id, enable, wire, current_frame());
  }
}

// --- UIT: canvas_item_set_use_identity_transform -------
//
// Conditional like PM1's hooks (/11 only). A global-coordinate CPUParticles2D sends true
// (cpu_particles_2d.cpp:115 through canvas_item.cpp:1072-1088): its item then draws with the
// canvas transform alone, while its children keep the composed one (renderer_canvas_cull.cpp:257,
// :330-333, :373-377). The call passes through first, then the mirror takes the flag.

void hook_set_use_identity_transform(void *self, RID item, bool enable) {
  OffmainGuard inflight;

  bump(kSetUseIdentityTransform);
  original<FnRidBool>(kSetUseIdentityTransform)(self, item, enable);
  if (streaming()) {
    mirror().set_use_identity_transform(item.id, enable, current_frame());
  }
}

void hook_set_custom_rect(void *self, RID item, bool enabled, const Rect2 *rect) {
  OffmainGuard inflight;

  bump(kSetCustomRect);
  if (rect != nullptr) {
    ItemCustomRectKey key;
    zero(&key);
    key.item = item.id;
    key.enabled = enabled;
    key.rect = *rect;
    log_entry(&g_set_custom_rects, pod(key));
    if (streaming()) {
      mirror().set_custom_rect(item.id, enabled, to_rect(*rect), current_frame());
    }
  }
  original<FnSetCustomRect>(kSetCustomRect)(self, item, enabled, rect);
}

void hook_set_self_modulate(void *self, RID item, const Color *color) {
  OffmainGuard inflight;

  bump(kSetSelfModulate);
  if (color != nullptr) {
    ItemColorKey key;
    zero(&key);
    key.item = item.id;
    key.color = *color;
    log_entry(&g_set_self_modulates, pod(key));
    if (streaming()) {
      mirror().set_self_modulate(item.id, to_color(*color), current_frame());
    }
  }
  original<FnSetModulate>(kSetSelfModulate)(self, item, color);
}

void hook_set_visibility_layer(void *self, RID item, uint32_t layer) {
  OffmainGuard inflight;

  bump(kSetVisibilityLayer);
  log_entry(&g_set_visibility_layers, item_value(item, static_cast<int64_t>(layer)));
  if (streaming()) {
    mirror().set_visibility_layer(item.id, layer, current_frame());
  }
  original<FnRidU32>(kSetVisibilityLayer)(self, item, layer);
}

void hook_set_z_index(void *self, RID item, int z) {
  OffmainGuard inflight;

  bump(kSetZIndex);
  log_entry(&g_set_z_indices, item_value(item, z));
  if (streaming()) {
    mirror().set_z_index(item.id, z, current_frame());
  }
  original<FnRidInt>(kSetZIndex)(self, item, z);
}

void hook_set_draw_index(void *self, RID item, int index) {
  OffmainGuard inflight;

  bump(kSetDrawIndex);
  log_entry(&g_set_draw_indices, item_value(item, index));
  if (streaming()) {
    mirror().set_draw_index(item.id, index, current_frame());
  }
  original<FnRidInt>(kSetDrawIndex)(self, item, index);
}

void hook_set_z_as_relative(void *self, RID item, bool relative) {
  OffmainGuard inflight;

  bump(kSetZAsRelative);
  log_entry(&g_set_z_as_relatives, item_value(item, relative ? 1 : 0));
  if (streaming()) {
    mirror().set_z_relative(item.id, relative, current_frame());
  }
  original<FnRidBool>(kSetZAsRelative)(self, item, relative);
}

void hook_set_draw_behind_parent(void *self, RID item, bool behind) {
  OffmainGuard inflight;

  bump(kSetDrawBehindParent);
  log_entry(&g_set_draw_behinds, item_value(item, behind ? 1 : 0));
  if (streaming()) {
    mirror().set_behind(item.id, behind, current_frame());
  }
  original<FnRidBool>(kSetDrawBehindParent)(self, item, behind);
}

void hook_set_default_texture_filter(void *self, RID item, int32_t filter) {
  OffmainGuard inflight;

  bump(kSetDefaultTextureFilter);
  log_entry(&g_item_texture_filters, item_value(item, filter));
  if (streaming()) {
    mirror().set_texture_filter(item.id, filter, current_frame());
  }
  original<FnRidEnum>(kSetDefaultTextureFilter)(self, item, filter);
#if SCENEWIRE_DEV_PATHS
  resources().canvas_item_set_default_texture_filter(tap_context(), item.id, filter);
#endif
}

void hook_set_default_texture_repeat(void *self, RID item, int32_t repeat) {
  OffmainGuard inflight;

  bump(kSetDefaultTextureRepeat);
  log_entry(&g_item_texture_repeats, item_value(item, repeat));
  if (streaming()) {
    mirror().set_texture_repeat(item.id, repeat, current_frame());
  }
  original<FnRidEnum>(kSetDefaultTextureRepeat)(self, item, repeat);
#if SCENEWIRE_DEV_PATHS
  resources().canvas_item_set_default_texture_repeat(tap_context(), item.id, repeat);
#endif
}

void hook_add_lcd_texture_rect_region(void *self, RID item, const Rect2 *rect, RID texture,
                                      const Rect2 *source, const Color *modulate) {
  OffmainGuard inflight;

  bump(kAddLcdTextureRectRegion);
  tap_unsupported(item, "canvas_item_add_lcd_texture_rect_region");
  if (rect != nullptr && source != nullptr && modulate != nullptr) {
    LcdRectKey key;
    zero(&key);
    key.item = item.id;
    key.rect = *rect;
    key.texture = texture.id;
    key.source = *source;
    key.modulate = *modulate;
    log_entry(&g_lcd_rects, pod(key));
  }
  original<FnAddLcdTextureRectRegion>(kAddLcdTextureRectRegion)(self, item, rect, texture, source,
                                                                modulate);
}

// --- calibrator 6 hook ------------------------------
//
// canvas_item_add_clip_ignore was an unsupported command (reason unsupported-op) until G5d; it is
// now the /4 add_clip_ignore command, replayed in order. The hook still logs
// it (item, ignore) into counters.json's captured, deduplicated like every other optional setter,
// so a calibration run can tell the two toggle directions apart.

void hook_add_clip_ignore(void *self, RID item, bool ignore) {
  OffmainGuard inflight;

  bump(kAddClipIgnore);
  log_entry(&g_clip_ignores, item_value(item, ignore ? 1 : 0));
  if (streaming()) {
    mirror().add_clip_ignore(item.id, ignore, current_frame());
  }
  original<FnRidBool>(kAddClipIgnore)(self, item, ignore);
}
}  // namespace

namespace hooks_impl {

void *add_rect_no_aa_thunk() {
  return as_ptr(&AttachmentThunk<kAddRect, &hook_add_rect_no_aa>::call);
}
template <> void *thunk_ptr<kAddRect>() { return as_ptr(&AttachmentThunk<kAddRect, &hook_add_rect>::call); }
template <> void *thunk_ptr<kAddTextureRect>() { return as_ptr(&AttachmentThunk<kAddTextureRect, &hook_add_texture_rect>::call); }
template <> void *thunk_ptr<kAddTextureRectRegion>() { return as_ptr(&AttachmentThunk<kAddTextureRectRegion, &hook_add_texture_rect_region>::call); }
template <> void *thunk_ptr<kAddMsdfTextureRectRegion>() { return as_ptr(&AttachmentThunk<kAddMsdfTextureRectRegion, &hook_add_msdf_texture_rect_region>::call); }
template <> void *thunk_ptr<kAddPolygon>() { return as_ptr(&AttachmentThunk<kAddPolygon, &hook_add_polygon>::call); }
template <> void *thunk_ptr<kAddTriangleArray>() { return as_ptr(&AttachmentThunk<kAddTriangleArray, &hook_add_triangle_array>::call); }
template <> void *thunk_ptr<kAddMesh>() { return as_ptr(&AttachmentThunk<kAddMesh, &hook_add_mesh>::call); }
template <> void *thunk_ptr<kAddMultimesh>() { return as_ptr(&AttachmentThunk<kAddMultimesh, &hook_add_multimesh>::call); }
template <> void *thunk_ptr<kAddNinePatch>() { return as_ptr(&AttachmentThunk<kAddNinePatch, &hook_add_nine_patch>::call); }
template <> void *thunk_ptr<kAddPrimitive>() { return as_ptr(&AttachmentThunk<kAddPrimitive, &hook_add_primitive>::call); }
template <> void *thunk_ptr<kAddLine>() { return as_ptr(&AttachmentThunk<kAddLine, &hook_add_line>::call); }
template <> void *thunk_ptr<kAddPolyline>() { return as_ptr(&AttachmentThunk<kAddPolyline, &hook_add_polyline>::call); }
void *add_circle_no_aa_thunk() {
  return as_ptr(&AttachmentThunk<kAddCircle, &hook_add_circle_no_aa>::call);
}
template <> void *thunk_ptr<kAddCircle>() { return as_ptr(&AttachmentThunk<kAddCircle, &hook_add_circle>::call); }
template <> void *thunk_ptr<kAddSetTransform>() { return as_ptr(&AttachmentThunk<kAddSetTransform, &hook_add_set_transform>::call); }
template <> void *thunk_ptr<kSetTransform>() { return as_ptr(&AttachmentThunk<kSetTransform, &hook_set_transform>::call); }
template <> void *thunk_ptr<kSetModulate>() { return as_ptr(&AttachmentThunk<kSetModulate, &hook_set_modulate>::call); }
template <> void *thunk_ptr<kCanvasItemCreate>() { return as_ptr(&AttachmentThunk<kCanvasItemCreate, &hook_canvas_item_create>::call); }
template <> void *thunk_ptr<kCanvasItemClear>() { return as_ptr(&AttachmentThunk<kCanvasItemClear, &hook_canvas_item_clear>::call); }
template <> void *thunk_ptr<kSetMaterial>() { return as_ptr(&AttachmentThunk<kSetMaterial, &hook_set_material>::call); }
template <> void *thunk_ptr<kSetParent>() { return as_ptr(&AttachmentThunk<kSetParent, &hook_set_parent>::call); }
template <> void *thunk_ptr<kSetVisible>() { return as_ptr(&AttachmentThunk<kSetVisible, &hook_set_visible>::call); }
template <> void *thunk_ptr<kSetClip>() { return as_ptr(&AttachmentThunk<kSetClip, &hook_set_clip>::call); }
template <> void *thunk_ptr<kSetCustomRect>() { return as_ptr(&AttachmentThunk<kSetCustomRect, &hook_set_custom_rect>::call); }
template <> void *thunk_ptr<kSetSelfModulate>() { return as_ptr(&AttachmentThunk<kSetSelfModulate, &hook_set_self_modulate>::call); }
template <> void *thunk_ptr<kSetVisibilityLayer>() { return as_ptr(&AttachmentThunk<kSetVisibilityLayer, &hook_set_visibility_layer>::call); }
template <> void *thunk_ptr<kSetZIndex>() { return as_ptr(&AttachmentThunk<kSetZIndex, &hook_set_z_index>::call); }
template <> void *thunk_ptr<kSetDrawIndex>() { return as_ptr(&AttachmentThunk<kSetDrawIndex, &hook_set_draw_index>::call); }
template <> void *thunk_ptr<kSetZAsRelative>() { return as_ptr(&AttachmentThunk<kSetZAsRelative, &hook_set_z_as_relative>::call); }
template <> void *thunk_ptr<kSetDrawBehindParent>() { return as_ptr(&AttachmentThunk<kSetDrawBehindParent, &hook_set_draw_behind_parent>::call); }
template <> void *thunk_ptr<kSetDefaultTextureFilter>() { return as_ptr(&AttachmentThunk<kSetDefaultTextureFilter, &hook_set_default_texture_filter>::call); }
template <> void *thunk_ptr<kSetDefaultTextureRepeat>() { return as_ptr(&AttachmentThunk<kSetDefaultTextureRepeat, &hook_set_default_texture_repeat>::call); }
template <> void *thunk_ptr<kAddLcdTextureRectRegion>() { return as_ptr(&AttachmentThunk<kAddLcdTextureRectRegion, &hook_add_lcd_texture_rect_region>::call); }
template <> void *thunk_ptr<kAddClipIgnore>() { return as_ptr(&AttachmentThunk<kAddClipIgnore, &hook_add_clip_ignore>::call); }
void *add_multiline_no_aa_thunk() {
  return as_ptr(&AttachmentThunk<kAddMultiline, &hook_add_multiline_no_aa>::call);
}
template <> void *thunk_ptr<kAddMultiline>() { return as_ptr(&AttachmentThunk<kAddMultiline, &hook_add_multiline>::call); }
template <> void *thunk_ptr<kAddParticles>() { return as_ptr(&AttachmentThunk<kAddParticles, &hook_add_particles>::call); }
template <> void *thunk_ptr<kAddAnimationSlice>() { return as_ptr(&AttachmentThunk<kAddAnimationSlice, &hook_add_animation_slice>::call); }
template <> void *thunk_ptr<kAttachSkeleton>() { return as_ptr(&AttachmentThunk<kAttachSkeleton, &hook_attach_skeleton>::call); }
template <> void *thunk_ptr<kSetCopyToBackbuffer>() { return as_ptr(&AttachmentThunk<kSetCopyToBackbuffer, &hook_set_copy_to_backbuffer>::call); }
template <> void *thunk_ptr<kSetCanvasGroupMode>() { return as_ptr(&AttachmentThunk<kSetCanvasGroupMode, &hook_set_canvas_group_mode>::call); }
template <> void *thunk_ptr<kSetUseIdentityTransform>() { return as_ptr(&AttachmentThunk<kSetUseIdentityTransform, &hook_set_use_identity_transform>::call); }
}  // namespace hooks_impl

}  // namespace grc

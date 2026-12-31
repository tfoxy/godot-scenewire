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
//   1780: virtual void draw(bool p_swap_buffers = true, double frame_step = 0.0) = 0;
//   RasterizerGLES3::begin_frame adds frame_step to shader TIME.
using FnDraw = void (*)(void *, bool, double);
//
// --- calibrator 3 (optional): gate 0's retained canvas mirror -----------------
//
//   1033: virtual void viewport_set_canvas_transform(RID p_viewport, RID p_canvas,
//                                                    const Transform2D &p_offset) = 0;
using FnViewportSetCanvasTransform = void (*)(void *, RID, RID, const Transform2D *);
//    265: virtual void material_set_shader(RID, RID) = 0;
//   1645: virtual void canvas_light_attach_to_canvas(RID, RID) = 0;
//         (FnSetMaterial: the same ABI as canvas_item_set_material)
//   1528: virtual void canvas_set_modulate(RID, const Color &) = 0;
//         (FnSetModulate: the same ABI as canvas_item_set_modulate)
//   1610: virtual void canvas_item_set_use_parent_material(RID, bool) = 0;
//         (FnRidBool: the same ABI as canvas_item_set_clip)
//   1612: virtual void canvas_item_set_instance_shader_parameter(RID, const StringName &,
//                                                                const Variant &) = 0;
//         (FnMaterialSetParam: the same ABI as material_set_param)
//
// --- calibrator 9 (optional): CanvasLayer attach/stacking/removal,
// canvas-item mirroring/repeat and the root's global canvas transform. Decoded and hook-logged
// them; each also taps the mirror (render-stream/6). canvas_set_item_mirroring's REAL ABI takes two RIDs (p_canvas, p_item),
// not the one the protocol notes' shorthand describes -- confirmed against
// ../../../godot-4.5.1-stable/servers/rendering_server.h:1526, trusted over a secondary description per
// the repository rule to prefer the local Godot sources -----------------------------------------------------------------
//
//   1032: virtual void viewport_remove_canvas(RID p_viewport, RID p_canvas) = 0;
//         (FnSetMaterial: the same ABI as viewport_attach_canvas)
//   1043: virtual void viewport_set_global_canvas_transform(RID, const Transform2D &) = 0;
using FnViewportSetGlobalCanvasTransform = void (*)(void *, RID, const Transform2D *);
//   1044: virtual void viewport_set_canvas_stacking(RID p_viewport, RID p_canvas, int p_layer,
//                                                   int p_sublayer) = 0;
using FnViewportSetCanvasStacking = void (*)(void *, RID, RID, int32_t, int32_t);
//   1526: virtual void canvas_set_item_mirroring(RID p_canvas, RID p_item,
//                                                const Point2 &p_mirroring) = 0;
using FnCanvasSetItemMirroring = void (*)(void *, RID, RID, const Point2 *);
//   1527: virtual void canvas_set_item_repeat(RID p_item, const Point2 &p_repeat_size,
//                                             int p_repeat_times) = 0;
using FnCanvasSetItemRepeat = void (*)(void *, RID, const Point2 *, int32_t);
//   1529: virtual void canvas_set_parent(RID p_canvas, RID p_parent, float p_scale) = 0;
using FnCanvasSetParent = void (*)(void *, RID, RID, float);
//    147: virtual void texture_proxy_update(RID p_texture, RID p_proxy_to) = 0;
//    984: virtual void viewport_set_parent_viewport(RID p_viewport, RID p_parent_viewport) = 0;
//   1029: virtual void viewport_attach_camera(RID p_viewport, RID p_camera) = 0;
//   1030: virtual void viewport_set_scenario(RID p_viewport, RID p_scenario) = 0;
//   1448: virtual void instance_set_scenario(RID p_instance, RID p_scenario) = 0;
//         (FnSetMaterial: two RIDs)
//    944: virtual RID viewport_create() = 0;
//         (FnCreate)
//    982: virtual void viewport_set_size(RID p_viewport, int p_width, int p_height) = 0;
using FnViewportSetSize = void (*)(void *, RID, int, int);
// 4.7.2 adds the view count (servers/rendering/rendering_server.h:542).
using FnViewportSetSizeViews = void (*)(void *, RID, int, int, int);

// --- calibrator 9 hooks: decoded, hook-logged and mirror-tapped
// ----------------------------------------------------------------------------

void hook_viewport_remove_canvas(void *self, RID viewport, RID canvas) {
  OffmainGuard inflight;

  bump(kViewportRemoveCanvas);
  log_entry(&g_viewport_remove_canvases, rids(viewport.id, canvas.id));
  if (streaming()) {
    mirror().viewport_remove_canvas(viewport.id, canvas.id, current_frame());
  }
#if SCENEWIRE_DEV_PATHS
  if (log_active()) {
    resources().viewport_remove_canvas(tap_context(), viewport.id, canvas.id);
  }
#endif
  original<FnSetMaterial>(kViewportRemoveCanvas)(self, viewport, canvas);
}

void hook_viewport_set_global_canvas_transform(void *self, RID viewport,
                                                const Transform2D *transform) {
  OffmainGuard inflight;

  bump(kViewportSetGlobalCanvasTransform);
  if (transform != nullptr) {
    ViewportTransformKey key;
    zero(&key);
    key.viewport = viewport.id;
    key.transform = *transform;
    log_entry(&g_viewport_global_canvas_transforms, pod(key));
    if (streaming()) {
      mirror().viewport_set_global_canvas_transform(viewport.id, to_xform(*transform),
                                                    current_frame());
    }
#if SCENEWIRE_DEV_PATHS
    if (log_active()) {
      resources().viewport_set_global_canvas_transform(tap_context(), viewport.id,
                                                        &transform->columns[0].x);
    }
#endif
  }
  original<FnViewportSetGlobalCanvasTransform>(kViewportSetGlobalCanvasTransform)(self, viewport,
                                                                                   transform);
}

void hook_viewport_set_canvas_stacking(void *self, RID viewport, RID canvas, int32_t layer,
                                        int32_t sublayer) {
  OffmainGuard inflight;

  bump(kViewportSetCanvasStacking);
  CanvasStackingKey key;
  zero(&key);
  key.viewport = viewport.id;
  key.canvas = canvas.id;
  key.layer = layer;
  key.sublayer = sublayer;
  log_entry(&g_canvas_stackings, pod(key));
  if (streaming()) {
    mirror().viewport_set_canvas_stacking(viewport.id, canvas.id, layer, sublayer,
                                          current_frame());
  }
#if SCENEWIRE_DEV_PATHS
  if (log_active()) {
    resources().viewport_set_canvas_stacking(tap_context(), viewport.id, canvas.id, layer,
                                              sublayer);
  }
#endif
  original<FnViewportSetCanvasStacking>(kViewportSetCanvasStacking)(self, viewport, canvas, layer,
                                                                     sublayer);
}

// canvas_set_item_mirroring's real ABI takes two RIDs (p_canvas, p_item); see the ABI comment
// block above.
void hook_canvas_set_item_mirroring(void *self, RID canvas, RID item, const Point2 *mirroring) {
  OffmainGuard inflight;

  bump(kCanvasSetItemMirroring);
  if (mirroring != nullptr) {
    CanvasItemMirroringKey key;
    zero(&key);
    key.canvas = canvas.id;
    key.item = item.id;
    key.mirroring = *mirroring;
    log_entry(&g_canvas_item_mirrorings, pod(key));
    if (streaming()) {
      mirror().canvas_set_item_mirroring(canvas.id, item.id, mirroring->x, mirroring->y,
                                         current_frame());
    }
#if SCENEWIRE_DEV_PATHS
    if (log_active()) {
      resources().canvas_set_item_mirroring(tap_context(), canvas.id, item.id, &mirroring->x);
    }
#endif
  }
  original<FnCanvasSetItemMirroring>(kCanvasSetItemMirroring)(self, canvas, item, mirroring);
}

void hook_canvas_set_item_repeat(void *self, RID item, const Point2 *repeat_size,
                                  int32_t repeat_times) {
  OffmainGuard inflight;

  bump(kCanvasSetItemRepeat);
  if (repeat_size != nullptr) {
    CanvasItemRepeatKey key;
    zero(&key);
    key.item = item.id;
    key.repeat_size = *repeat_size;
    key.repeat_times = repeat_times;
    log_entry(&g_canvas_item_repeats, pod(key));
    if (streaming()) {
      mirror().canvas_set_item_repeat(item.id, repeat_size->x, repeat_size->y, repeat_times,
                                      current_frame());
    }
#if SCENEWIRE_DEV_PATHS
    if (log_active()) {
      resources().canvas_set_item_repeat(tap_context(), item.id, &repeat_size->x, repeat_times);
    }
#endif
  }
  original<FnCanvasSetItemRepeat>(kCanvasSetItemRepeat)(self, item, repeat_size, repeat_times);
}

void hook_canvas_set_parent(void *self, RID canvas, RID parent, float scale) {
  OffmainGuard inflight;

  bump(kCanvasSetParent);
  CanvasParentKey key;
  zero(&key);
  key.canvas = canvas.id;
  key.parent = parent.id;
  key.scale = scale;
  log_entry(&g_canvas_set_parents, pod(key));
  if (streaming()) {
    mirror().canvas_set_parent(canvas.id, parent.id, current_frame());
  }
#if SCENEWIRE_DEV_PATHS
  if (log_active()) {
    resources().canvas_set_parent(tap_context(), canvas.id, parent.id);
  }
#endif
  original<FnCanvasSetParent>(kCanvasSetParent)(self, canvas, parent, scale);
}

// --- calibrator 3 hooks --------------------------------------------------------

void hook_viewport_attach_canvas(void *self, RID viewport, RID canvas) {
  OffmainGuard inflight;

  bump(kViewportAttachCanvas);
  log_entry(&g_viewport_attaches, rids(viewport.id, canvas.id));
  if (streaming()) {
    mirror().viewport_attach_canvas(viewport.id, canvas.id, current_frame());
  }
  original<FnSetMaterial>(kViewportAttachCanvas)(self, viewport, canvas);
}

void hook_viewport_set_canvas_transform(void *self, RID viewport, RID canvas,
                                        const Transform2D *transform) {
  OffmainGuard inflight;

  bump(kViewportSetCanvasTransform);
  if (transform != nullptr) {
    ViewportCanvasTransformKey key;
    zero(&key);
    key.viewport = viewport.id;
    key.canvas = canvas.id;
    key.transform = *transform;
    log_entry(&g_viewport_canvas_transforms, pod(key));
    if (streaming()) {
      mirror().viewport_set_canvas_transform(viewport.id, canvas.id, to_xform(*transform),
                                             current_frame());
    }
  }
  original<FnViewportSetCanvasTransform>(kViewportSetCanvasTransform)(self, viewport, canvas,
                                                                      transform);
}

RID hook_canvas_create(void *self) {
  OffmainGuard inflight;

  bump(kCanvasCreate);
  const RID result = original<FnCreate>(kCanvasCreate)(self);
  log_entry(&g_canvas_creates, rids(result.id));
  if (streaming()) {
    mirror().canvas_create(result.id, current_frame());
  }
  return result;
}

// --- VS2: family `viewport` (viewport-surfaces-design.md Q3a, Q3b) ------------------------------
//
// Every thunk counts (bump, first), passes the call through, then taps the mirror while streaming;
// the mirror ignores every viewport tap unless viewports are live (rs_mirror.h set_viewports), so a
// session below /16 is what it was. The registry records the two new kinds only when viewports are
// live, standby included (rs_standby.cpp installs the four recording slots), so a late arm knows
// the pre-arm viewports and proxies without reading them back. The texture-identity taps (the
// viewport's own texture entry, the proxies) hold g_texture_order with the usual re-check.

bool viewports_record() {
  return g_viewports_live.load(std::memory_order_relaxed) && rs::registry_on();
}

RID hook_texture_proxy_create(void *self, RID base) {
  OffmainGuard inflight;

  bump(kTextureProxyCreate);
  const uint64_t adjacent = take_adjacent_viewport(base.id);
  const RID result = original<FnRidToRid>(kTextureProxyCreate)(self, base);
  if (viewports_record()) {
    rs::registry_note_proxy_create(result.id, base.id, adjacent);
  }
  if (streaming()) {
    std::lock_guard<std::mutex> order(g_texture_order);
    if (streaming()) {
      mirror().texture_proxy_create(result.id, base.id, adjacent, current_frame());
      if (g_viewports_live.load(std::memory_order_relaxed)) {  // a log id where the mirror mints one
        resources().texture_proxy_create(tap_context(), result.id, base.id, adjacent,
                                         omitted("texture_proxy_create"));
      }
    }
  }
  return result;
}

void hook_texture_proxy_update(void *self, RID proxy, RID base) {
  OffmainGuard inflight;

  bump(kTextureProxyUpdate);
  const uint64_t adjacent = take_adjacent_viewport(base.id);
  original<FnSetMaterial>(kTextureProxyUpdate)(self, proxy, base);
  if (viewports_record()) {
    rs::registry_note_proxy_update(proxy.id, base.id, adjacent);
  }
  if (streaming()) {
    std::lock_guard<std::mutex> order(g_texture_order);
    if (streaming()) {
      mirror().texture_proxy_update(proxy.id, base.id, adjacent, current_frame());
      if (g_viewports_live.load(std::memory_order_relaxed)) {
        resources().texture_proxy_update(tap_context(), proxy.id, base.id, adjacent,
                                         omitted("texture_proxy_update"));
      }
    }
  }
}

RID hook_viewport_create(void *self) {
  OffmainGuard inflight;

  bump(kViewportCreate);
  const RID result = original<FnCreate>(kViewportCreate)(self);
  if (g_viewports_live.load(std::memory_order_relaxed)) {
    registry_create(result.id, rs::RegistryKind::Viewport);
  }
  if (streaming()) {
    std::lock_guard<std::mutex> order(g_texture_order);
    if (streaming()) {
      mirror().viewport_create(result.id, current_frame());
      if (g_viewports_live.load(std::memory_order_relaxed)) {
        resources().viewport_create(tap_context(), result.id, omitted("viewport_create"));
      }
    }
  }
  return result;
}

RID hook_viewport_get_texture(void *self, RID viewport) {
  OffmainGuard inflight;

  bump(kViewportGetTexture);
  const RID result = original<FnRidToRid>(kViewportGetTexture)(self, viewport);
  t_vp_pending = PendingViewportTexture{viewport.id, result.id, t_hook_seq};
  if (viewports_record()) {
    rs::registry_note_viewport_texture(viewport.id, result.id);
  }
  if (streaming()) {
    std::lock_guard<std::mutex> order(g_texture_order);
    if (streaming()) {
      mirror().viewport_get_texture(viewport.id, result.id, current_frame());
      if (g_viewports_live.load(std::memory_order_relaxed)) {
        resources().viewport_get_texture(tap_context(), viewport.id, result.id,
                                         omitted("viewport_get_texture"));
      }
    }
  }
  return result;
}

void hook_viewport_set_size(void *self, RID viewport, int width, int height) {
  OffmainGuard inflight;

  bump(kViewportSetSize);
  original<FnViewportSetSize>(kViewportSetSize)(self, viewport, width, height);
  if (streaming()) {
    mirror().viewport_set_size(viewport.id, width, height, current_frame());
  }
}

// The engine draws no 2D in a viewport whose view count is not 1, but the wire has no reason
// for that: the size is streamed as ever and the call is counted.
void hook_viewport_set_size_views(void *self, RID viewport, int width, int height,
                                  int view_count) {
  OffmainGuard inflight;

  bump(kViewportSetSize);
  original<FnViewportSetSizeViews>(kViewportSetSize)(self, viewport, width, height, view_count);
  if (view_count != 1) {
    g_viewport_view_count_other.fetch_add(1, std::memory_order_relaxed);
  }
  if (streaming()) {
    mirror().viewport_set_size(viewport.id, width, height, current_frame());
  }
}

void hook_viewport_set_active(void *self, RID viewport, bool active) {
  OffmainGuard inflight;

  bump(kViewportSetActive);
  original<FnRidBool>(kViewportSetActive)(self, viewport, active);
  if (streaming()) {
    mirror().viewport_set_active(viewport.id, active, current_frame());
  }
}

void hook_viewport_set_parent_viewport(void *self, RID viewport, RID parent) {
  OffmainGuard inflight;

  bump(kViewportSetParentViewport);
  original<FnSetMaterial>(kViewportSetParentViewport)(self, viewport, parent);
  if (streaming()) {
    mirror().viewport_set_parent_viewport(viewport.id, parent.id, current_frame());
  }
}

void hook_viewport_set_canvas_cull_mask(void *self, RID viewport, uint32_t mask) {
  OffmainGuard inflight;

  bump(kViewportSetCanvasCullMask);
  original<FnRidU32>(kViewportSetCanvasCullMask)(self, viewport, mask);
  if (g_canvas2d) {
    mirror().note_viewport_cull_mask(viewport.id, mask);
  }
  if (streaming()) {
    mirror().viewport_set_canvas_cull_mask(viewport.id, mask, current_frame());
  }
}

void hook_viewport_set_update_mode(void *self, RID viewport, int32_t mode) {
  OffmainGuard inflight;

  bump(kViewportSetUpdateMode);
  original<FnRidEnum>(kViewportSetUpdateMode)(self, viewport, mode);
  if (streaming()) {
    mirror().viewport_set_update_mode(viewport.id, mode, current_frame());
  }
}

void hook_viewport_set_clear_mode(void *self, RID viewport, int32_t mode) {
  OffmainGuard inflight;

  bump(kViewportSetClearMode);
  original<FnRidEnum>(kViewportSetClearMode)(self, viewport, mode);
  if (streaming()) {
    mirror().viewport_set_clear_mode(viewport.id, mode, current_frame());
  }
}

void hook_viewport_set_disable_3d(void *self, RID viewport, bool disable) {
  OffmainGuard inflight;

  bump(kViewportSetDisable3d);
  original<FnRidBool>(kViewportSetDisable3d)(self, viewport, disable);
  if (streaming()) {
    mirror().viewport_set_disable_3d(viewport.id, disable, current_frame());
  }
}

void hook_viewport_set_disable_2d(void *self, RID viewport, bool disable) {
  OffmainGuard inflight;

  bump(kViewportSetDisable2d);
  original<FnRidBool>(kViewportSetDisable2d)(self, viewport, disable);
  if (streaming()) {
    mirror().viewport_set_disable_2d(viewport.id, disable, current_frame());
  }
}

void hook_viewport_attach_camera(void *self, RID viewport, RID camera) {
  OffmainGuard inflight;

  bump(kViewportAttachCamera);
  original<FnSetMaterial>(kViewportAttachCamera)(self, viewport, camera);
  if (streaming()) {
    mirror().viewport_attach_camera(viewport.id, camera.id, current_frame());
  }
}

void hook_viewport_set_scenario(void *self, RID viewport, RID scenario) {
  OffmainGuard inflight;

  bump(kViewportSetScenario);
  original<FnSetMaterial>(kViewportSetScenario)(self, viewport, scenario);
  if (streaming()) {
    mirror().viewport_set_scenario(viewport.id, scenario.id, current_frame());
  }
}

void hook_viewport_set_transparent_background(void *self, RID viewport, bool enabled) {
  OffmainGuard inflight;

  bump(kViewportSetTransparentBackground);
  original<FnRidBool>(kViewportSetTransparentBackground)(self, viewport, enabled);
  if (streaming()) {
    mirror().viewport_set_transparent_background(viewport.id, enabled, current_frame());
  }
}

void hook_viewport_set_use_hdr_2d(void *self, RID viewport, bool use_hdr) {
  OffmainGuard inflight;

  bump(kViewportSetUseHdr2d);
  original<FnRidBool>(kViewportSetUseHdr2d)(self, viewport, use_hdr);
  if (streaming()) {
    mirror().viewport_set_use_hdr_2d(viewport.id, use_hdr, current_frame());
  }
}

void hook_viewport_set_snap_2d_transforms_to_pixel(void *self, RID viewport, bool enabled) {
  OffmainGuard inflight;

  bump(kViewportSetSnap2dTransformsToPixel);
  original<FnRidBool>(kViewportSetSnap2dTransformsToPixel)(self, viewport, enabled);
  if (g_canvas2d) {
    mirror().note_viewport_snap_transforms(viewport.id, enabled);
  }
  if (streaming()) {
    mirror().viewport_set_snap_2d_transforms(viewport.id, enabled, current_frame());
  }
}

void hook_viewport_set_snap_2d_vertices_to_pixel(void *self, RID viewport, bool enabled) {
  OffmainGuard inflight;

  bump(kViewportSetSnap2dVerticesToPixel);
  original<FnRidBool>(kViewportSetSnap2dVerticesToPixel)(self, viewport, enabled);
  if (g_canvas2d) {
    mirror().note_viewport_snap_vertices(viewport.id, enabled);
  }
  if (streaming()) {
    mirror().viewport_set_snap_2d_vertices(viewport.id, enabled, current_frame());
  }
}

void hook_viewport_set_msaa_2d(void *self, RID viewport, int32_t msaa) {
  OffmainGuard inflight;

  bump(kViewportSetMsaa2d);
  original<FnRidEnum>(kViewportSetMsaa2d)(self, viewport, msaa);
  if (streaming()) {
    mirror().viewport_set_msaa_2d(viewport.id, msaa, current_frame());
  }
}
}  // namespace

namespace hooks_impl {

void scenario_note(uint64_t instance, uint64_t scenario) {
  std::lock_guard<std::mutex> lock(g_scenario_mutex);
  const auto it = g_instance_scenario.find(instance);
  if (it != g_instance_scenario.end()) {
    auto count = g_scenario_instances.find(it->second);
    if (count != g_scenario_instances.end() && --count->second == 0) g_scenario_instances.erase(count);
    g_instance_scenario.erase(it);
  }
  if (instance != 0 && scenario != 0) {
    g_instance_scenario[instance] = scenario;
    ++g_scenario_instances[scenario];
  }
}
}  // namespace hooks_impl

namespace {
void (*g_after_draw)() = nullptr;
#if SCENEWIRE_DEV_PATHS
void (*g_before_draw)() = nullptr;
#endif
void (*g_after_sync)() = nullptr;
// Main thread. A frame_pre_draw handler can call force_draw, and the callback after a sync counts
// too: a handler it runs can call force_sync, force_draw or detach.
int g_draw_depth = 0;
}

bool hooks_in_draw() { return g_draw_depth != 0; }

void hooks_set_after_draw(void (*callback)()) { g_after_draw = callback; }
void hooks_set_after_sync(void (*callback)()) { g_after_sync = callback; }
#if SCENEWIRE_DEV_PATHS
void hooks_set_before_draw(void (*callback)()) { g_before_draw = callback; }
#endif

namespace {

void hook_instance_set_scenario(void *self, RID instance, RID scenario) {
  OffmainGuard inflight;

  bump(kInstanceSetScenario);
  original<FnSetMaterial>(kInstanceSetScenario)(self, instance, scenario);
  if (g_viewports_live.load(std::memory_order_relaxed)) {
    scenario_note(instance.id, scenario.id);
  }
  if (streaming()) {
    mirror().instance_set_scenario(instance.id, scenario.id, current_frame());
  }
}

void hook_draw(void *self, bool swap_buffers, double frame_step) {
  OffmainGuard inflight;

  bump(kDraw);
  const bool main = std::this_thread::get_id() == g_main_thread;
  if (main) {
    ++g_draw_depth;
    rs::shader_clock_draw(frame_step);
#if SCENEWIRE_DEV_PATHS
    if (g_draw_depth == 1 && g_before_draw) g_before_draw();
#endif
  }
  original<FnDraw>(kDraw)(self, swap_buffers, frame_step);
  if (main) {
    // The callback still runs inside this hook, so hooks_in_draw() must hold for it too.
    if (g_draw_depth == 1 && g_after_draw) g_after_draw();
    --g_draw_depth;
  }
}

// The main loop calls sync in every iteration, after the frame's processing and before it decides
// whether to draw. RenderingServer.force_sync() arrives here too.
void hook_sync(void *self) {
  OffmainGuard inflight;

  bump(kSync);
  original<void (*)(void *)>(kSync)(self);
  if (!g_after_sync || std::this_thread::get_id() != g_main_thread || g_draw_depth != 0) return;
  ++g_draw_depth;
  g_after_sync();
  --g_draw_depth;
}

void hook_viewport_set_default_texture_filter(void *self, RID viewport, int32_t filter) {
  OffmainGuard inflight;

  bump(kViewportSetDefaultTextureFilter);
  log_entry(&g_viewport_texture_filters, item_value(viewport, filter));
  if (streaming()) {
    mirror().viewport_set_texture_filter(viewport.id, filter, current_frame());
  }
  original<FnRidEnum>(kViewportSetDefaultTextureFilter)(self, viewport, filter);
#if SCENEWIRE_DEV_PATHS
  resources().viewport_set_default_texture_filter(tap_context(), viewport.id, filter);
#endif
}

void hook_viewport_set_default_texture_repeat(void *self, RID viewport, int32_t repeat) {
  OffmainGuard inflight;

  bump(kViewportSetDefaultTextureRepeat);
  log_entry(&g_viewport_texture_repeats, item_value(viewport, repeat));
  if (streaming()) {
    mirror().viewport_set_texture_repeat(viewport.id, repeat, current_frame());
  }
  original<FnRidEnum>(kViewportSetDefaultTextureRepeat)(self, viewport, repeat);
#if SCENEWIRE_DEV_PATHS
  resources().viewport_set_default_texture_repeat(tap_context(), viewport.id, repeat);
#endif
}
}  // namespace

namespace hooks_impl {

template <> void *thunk_ptr<kViewportAttachCanvas>() { return as_ptr(&AttachmentThunk<kViewportAttachCanvas, &hook_viewport_attach_canvas>::call); }
template <> void *thunk_ptr<kViewportSetCanvasTransform>() { return as_ptr(&AttachmentThunk<kViewportSetCanvasTransform, &hook_viewport_set_canvas_transform>::call); }
template <> void *thunk_ptr<kCanvasCreate>() { return as_ptr(&AttachmentThunk<kCanvasCreate, &hook_canvas_create>::call); }
template <> void *thunk_ptr<kViewportSetDefaultTextureFilter>() { return as_ptr(&AttachmentThunk<kViewportSetDefaultTextureFilter, &hook_viewport_set_default_texture_filter>::call); }
template <> void *thunk_ptr<kViewportSetDefaultTextureRepeat>() { return as_ptr(&AttachmentThunk<kViewportSetDefaultTextureRepeat, &hook_viewport_set_default_texture_repeat>::call); }
template <> void *thunk_ptr<kViewportRemoveCanvas>() { return as_ptr(&AttachmentThunk<kViewportRemoveCanvas, &hook_viewport_remove_canvas>::call); }
template <> void *thunk_ptr<kViewportSetGlobalCanvasTransform>() { return as_ptr(&AttachmentThunk<kViewportSetGlobalCanvasTransform, &hook_viewport_set_global_canvas_transform>::call); }
template <> void *thunk_ptr<kViewportSetCanvasStacking>() { return as_ptr(&AttachmentThunk<kViewportSetCanvasStacking, &hook_viewport_set_canvas_stacking>::call); }
template <> void *thunk_ptr<kCanvasSetItemMirroring>() { return as_ptr(&AttachmentThunk<kCanvasSetItemMirroring, &hook_canvas_set_item_mirroring>::call); }
template <> void *thunk_ptr<kCanvasSetItemRepeat>() { return as_ptr(&AttachmentThunk<kCanvasSetItemRepeat, &hook_canvas_set_item_repeat>::call); }
template <> void *thunk_ptr<kCanvasSetParent>() { return as_ptr(&AttachmentThunk<kCanvasSetParent, &hook_canvas_set_parent>::call); }
template <> void *thunk_ptr<kSync>() { return as_ptr(&AttachmentThunk<kSync, &hook_sync>::call); }
template <> void *thunk_ptr<kDraw>() { return as_ptr(&AttachmentThunk<kDraw, &hook_draw>::call); }
template <> void *thunk_ptr<kTextureProxyCreate>() { return as_ptr(&AttachmentThunk<kTextureProxyCreate, &hook_texture_proxy_create>::call); }
template <> void *thunk_ptr<kTextureProxyUpdate>() { return as_ptr(&AttachmentThunk<kTextureProxyUpdate, &hook_texture_proxy_update>::call); }
template <> void *thunk_ptr<kViewportCreate>() { return as_ptr(&AttachmentThunk<kViewportCreate, &hook_viewport_create>::call); }
template <> void *thunk_ptr<kViewportSetSize>() { return as_ptr(&AttachmentThunk<kViewportSetSize, &hook_viewport_set_size>::call); }
void *viewport_set_size_views_thunk() {
  return as_ptr(&AttachmentThunk<kViewportSetSize, &hook_viewport_set_size_views>::call);
}
template <> void *thunk_ptr<kViewportSetActive>() { return as_ptr(&AttachmentThunk<kViewportSetActive, &hook_viewport_set_active>::call); }
template <> void *thunk_ptr<kViewportSetParentViewport>() { return as_ptr(&AttachmentThunk<kViewportSetParentViewport, &hook_viewport_set_parent_viewport>::call); }
template <> void *thunk_ptr<kViewportSetCanvasCullMask>() { return as_ptr(&AttachmentThunk<kViewportSetCanvasCullMask, &hook_viewport_set_canvas_cull_mask>::call); }
template <> void *thunk_ptr<kViewportSetUpdateMode>() { return as_ptr(&AttachmentThunk<kViewportSetUpdateMode, &hook_viewport_set_update_mode>::call); }
template <> void *thunk_ptr<kViewportSetClearMode>() { return as_ptr(&AttachmentThunk<kViewportSetClearMode, &hook_viewport_set_clear_mode>::call); }
template <> void *thunk_ptr<kViewportGetTexture>() { return as_ptr(&AttachmentThunk<kViewportGetTexture, &hook_viewport_get_texture>::call); }
template <> void *thunk_ptr<kViewportSetDisable3d>() { return as_ptr(&AttachmentThunk<kViewportSetDisable3d, &hook_viewport_set_disable_3d>::call); }
template <> void *thunk_ptr<kViewportSetDisable2d>() { return as_ptr(&AttachmentThunk<kViewportSetDisable2d, &hook_viewport_set_disable_2d>::call); }
template <> void *thunk_ptr<kViewportAttachCamera>() { return as_ptr(&AttachmentThunk<kViewportAttachCamera, &hook_viewport_attach_camera>::call); }
template <> void *thunk_ptr<kViewportSetScenario>() { return as_ptr(&AttachmentThunk<kViewportSetScenario, &hook_viewport_set_scenario>::call); }
template <> void *thunk_ptr<kViewportSetTransparentBackground>() { return as_ptr(&AttachmentThunk<kViewportSetTransparentBackground, &hook_viewport_set_transparent_background>::call); }
template <> void *thunk_ptr<kViewportSetUseHdr2d>() { return as_ptr(&AttachmentThunk<kViewportSetUseHdr2d, &hook_viewport_set_use_hdr_2d>::call); }
template <> void *thunk_ptr<kViewportSetSnap2dTransformsToPixel>() { return as_ptr(&AttachmentThunk<kViewportSetSnap2dTransformsToPixel, &hook_viewport_set_snap_2d_transforms_to_pixel>::call); }
template <> void *thunk_ptr<kViewportSetSnap2dVerticesToPixel>() { return as_ptr(&AttachmentThunk<kViewportSetSnap2dVerticesToPixel, &hook_viewport_set_snap_2d_vertices_to_pixel>::call); }
template <> void *thunk_ptr<kViewportSetMsaa2d>() { return as_ptr(&AttachmentThunk<kViewportSetMsaa2d, &hook_viewport_set_msaa_2d>::call); }
template <> void *thunk_ptr<kInstanceSetScenario>() { return as_ptr(&AttachmentThunk<kInstanceSetScenario, &hook_instance_set_scenario>::call); }
}  // namespace hooks_impl

}  // namespace grc

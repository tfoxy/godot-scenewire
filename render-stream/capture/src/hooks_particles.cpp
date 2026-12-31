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
//   487: virtual void multimesh_set_mesh(RID p_multimesh, RID p_mesh) = 0;     (FnSetMaterial)
//   488: virtual void multimesh_instance_set_transform(RID p_multimesh, int p_index,
//            const Transform3D &p_transform) = 0;
using FnMultimeshSetTransform = void (*)(void *, RID, int, const Transform3D *);
//   489: virtual void multimesh_instance_set_transform_2d(RID p_multimesh, int p_index,
//            const Transform2D &p_transform) = 0;
using FnMultimeshSetTransform2d = void (*)(void *, RID, int, const Transform2D *);
//   490: virtual void multimesh_instance_set_color(RID p_multimesh, int p_index,
//            const Color &p_color) = 0;
//   491: virtual void multimesh_instance_set_custom_data(RID p_multimesh, int p_index,
//            const Color &p_color) = 0;
using FnMultimeshSetColor = void (*)(void *, RID, int, const Color *);
//   496: virtual void multimesh_set_custom_aabb(RID p_mesh, const AABB &p_aabb) = 0;
//        (FnMeshSetCustomAabb)
//   504: virtual void multimesh_set_buffer(RID p_multimesh, const Vector<float> &p_buffer) = 0;
using FnMultimeshSetBuffer = void (*)(void *, RID, const Vector<float> *);
//   510: virtual void multimesh_set_buffer_interpolated(RID p_multimesh,
//            const Vector<float> &p_buffer_curr, const Vector<float> &p_buffer_prev) = 0;
using FnMultimeshSetBufferInterpolated = void (*)(void *, RID, const Vector<float> *,
                                                  const Vector<float> *);
using FnParticlesEmit = void (*)(void *, RID, const Transform3D *, const Vector3 *, const Color *,
                                 const Color *, uint32_t);

// Multimesh hooks pass the call through first, then record it in the mirror. With the hook log
// open, they write a `kind: "multimesh"` line with the mirror's verdict. counters.json counts
// every call and reports how many the mirror saw, accepted and changed under `captured.multimesh`.

#if SCENEWIRE_DEV_PATHS
const char *hook_name(HookId id);

// `make_args()` returns the line's own arguments; it runs only when the line is written.
template <typename MakeArgs>
void mm_record(HookId id, uint64_t rid, const rs::Mirror::MultimeshCall &r,
               const MakeArgs &make_args) {
  g_mm_seen[id].fetch_add(1, std::memory_order_relaxed);
  if (r.accepted && !r.omitted) {
    g_mm_accepted[id].fetch_add(1, std::memory_order_relaxed);
  }
  if (r.changed) {
    g_mm_changed[id].fetch_add(1, std::memory_order_relaxed);
  }
  if (!resources().active() || !resources().wants_lines()) return;
  const auto args = make_args();  // before the context: a line carries the frame it is written in
  resources().multimesh_call(tap_context(), hook_name(id), rid, r.id, r.accepted, r.version,
                             args, r.omitted);
}

bool mm_logging() { return log_active(); }
#endif

RID hook_multimesh_create(void *self) {
  OffmainGuard inflight;

  bump(kMultimeshCreate);
  const RID result = original<FnCreate>(kMultimeshCreate)(self);
  registry_create(result.id, rs::RegistryKind::Multimesh);
  if (streaming()) {
    std::lock_guard<std::mutex> order(g_texture_order);
    if (!streaming()) return result;  // LS3: re-checked under the order lock
    [[maybe_unused]] const rs::Mirror::MultimeshCall r = mirror().multimesh_create(result.id, current_frame());
#if SCENEWIRE_DEV_PATHS
    if (mm_logging()) {
      mm_record(kMultimeshCreate, result.id, r, [&] { return rs::MultimeshArgs(); });
    }
#endif
  }
  return result;
}

GRC_HOOK_INLINE void record_multimesh_allocation(RID multimesh, int instances, int32_t format,
                                 bool colors, bool custom, bool indirect) {
  if (streaming()) {
    std::lock_guard<std::mutex> order(g_texture_order);
    if (!streaming()) return;  // LS3: re-checked under the order lock
    [[maybe_unused]] const rs::Mirror::MultimeshCall r = mirror().multimesh_allocate_data(
        multimesh.id, instances, format, colors, custom, indirect, current_frame());
#if SCENEWIRE_DEV_PATHS
    if (mm_logging()) {
      mm_record(kMultimeshAllocateData, multimesh.id, r, [&] {
        return rs::MultimeshArgs()
            .i64("instances", instances)
            .i64("format", format)
            .boolean("colors", colors)
            .boolean("custom", custom)
            .boolean("indirect", indirect);
      });
    }
#endif
  }
}

void hook_multimesh_allocate_data(void *self, RID multimesh, int instances, int32_t format,
                                  bool colors, bool custom, bool indirect) {
  OffmainGuard inflight;

  bump(kMultimeshAllocateData);
  original<FnMultimeshAllocateData>(kMultimeshAllocateData)(self, multimesh, instances, format,
                                                            colors, custom, indirect);
  if (rs::registry_on()) {  // LAR2: the allocation RenderingServer has no getter for
    rs::registry_note_multimesh_allocate(multimesh.id, instances, format, colors, custom, indirect);
  }
  record_multimesh_allocation(multimesh, instances, format, colors, custom, indirect);
}

void hook_multimesh_allocate_data_direct(void *self, RID multimesh, int instances, int32_t format,
                                  bool colors, bool custom) {
  OffmainGuard inflight;

  bump(kMultimeshAllocateData);
  original<decltype(&hook_multimesh_allocate_data_direct)>(kMultimeshAllocateData)(
      self, multimesh, instances, format, colors, custom);
  if (rs::registry_on()) {  // LAR2: the allocation RenderingServer has no getter for
    rs::registry_note_multimesh_allocate(multimesh.id, instances, format, colors, custom, false);
  }
  record_multimesh_allocation(multimesh, instances, format, colors, custom, false);
}

void hook_multimesh_set_mesh(void *self, RID multimesh, RID mesh) {
  OffmainGuard inflight;

  bump(kMultimeshSetMesh);
  rs::materialize(mesh.id, rs::RefKind::Mesh);  // G8r: a pre-arm mesh is adopted at first reference
  original<FnSetMaterial>(kMultimeshSetMesh)(self, multimesh, mesh);
  if (rs::registry_on()) {
    rs::registry_note_multimesh_mesh(multimesh.id, mesh.id);
  }
  if (streaming()) {
    std::lock_guard<std::mutex> order(g_texture_order);
    if (!streaming()) return;  // LS3: re-checked under the order lock
    [[maybe_unused]] const rs::Mirror::MultimeshCall r =
        mirror().multimesh_set_mesh(multimesh.id, mesh.id, current_frame());
#if SCENEWIRE_DEV_PATHS
    if (mm_logging()) {
      mm_record(kMultimeshSetMesh, multimesh.id, r, [&] {
        return rs::MultimeshArgs().rid("mesh", mesh.id);
      });
    }
#endif
  }
}

void hook_multimesh_instance_set_transform(void *self, RID multimesh, int index,
                                           const Transform3D *transform) {
  OffmainGuard inflight;

  bump(kMultimeshInstanceSetTransform);
  original<FnMultimeshSetTransform>(kMultimeshInstanceSetTransform)(self, multimesh, index,
                                                                    transform);
  if (rs::registry_on()) {  // LAR2: the dummy drops instance setters (design O3)
    rs::registry_note_multimesh_instance_edit(multimesh.id);
  }
  if (streaming() && transform != nullptr) {
    // set_buffer's 3d layout (mesh_storage.cpp:1751-1762): each basis row, then its origin.
    const float *b = transform->basis;
    const std::array<float, 12> t = {b[0], b[1], b[2], transform->origin.x,
                                     b[3], b[4], b[5], transform->origin.y,
                                     b[6], b[7], b[8], transform->origin.z};
    std::lock_guard<std::mutex> order(g_texture_order);
    if (!streaming()) return;  // LS3: re-checked under the order lock
    [[maybe_unused]] const rs::Mirror::MultimeshCall r =
        mirror().multimesh_instance_set_transform(multimesh.id, index, t, current_frame());
#if SCENEWIRE_DEV_PATHS
    if (mm_logging()) {
      mm_record(kMultimeshInstanceSetTransform, multimesh.id, r, [&] {
        return rs::MultimeshArgs().i64("index", index).floats("transform", t.data(), t.size());
      });
    }
#endif
  }
}

void hook_multimesh_instance_set_transform_2d(void *self, RID multimesh, int index,
                                              const Transform2D *transform) {
  OffmainGuard inflight;

  bump(kMultimeshInstanceSetTransform2d);
  original<FnMultimeshSetTransform2d>(kMultimeshInstanceSetTransform2d)(self, multimesh, index,
                                                                        transform);
  if (rs::registry_on()) {  // LAR2: the dummy drops instance setters (design O3)
    rs::registry_note_multimesh_instance_edit(multimesh.id);
  }
  if (streaming() && transform != nullptr) {
    const rs2::Xform t = to_xform(*transform);
    std::lock_guard<std::mutex> order(g_texture_order);
    if (!streaming()) return;  // LS3: re-checked under the order lock
    [[maybe_unused]] const rs::Mirror::MultimeshCall r =
        mirror().multimesh_instance_set_transform_2d(multimesh.id, index, t, current_frame());
#if SCENEWIRE_DEV_PATHS
    if (mm_logging()) {
      mm_record(kMultimeshInstanceSetTransform2d, multimesh.id, r, [&] {
        return rs::MultimeshArgs().i64("index", index).floats("transform", t.data(), t.size());
      });
    }
#endif
  }
}

void hook_multimesh_instance_set_color(void *self, RID multimesh, int index, const Color *color) {
  OffmainGuard inflight;

  bump(kMultimeshInstanceSetColor);
  original<FnMultimeshSetColor>(kMultimeshInstanceSetColor)(self, multimesh, index, color);
  if (rs::registry_on()) {  // LAR2: the dummy drops instance setters (design O3)
    rs::registry_note_multimesh_instance_edit(multimesh.id);
  }
  if (streaming() && color != nullptr) {
    const rs2::Color4 c = to_color(*color);
    std::lock_guard<std::mutex> order(g_texture_order);
    if (!streaming()) return;  // LS3: re-checked under the order lock
    [[maybe_unused]] const rs::Mirror::MultimeshCall r =
        mirror().multimesh_instance_set_color(multimesh.id, index, c, current_frame());
#if SCENEWIRE_DEV_PATHS
    if (mm_logging()) {
      mm_record(kMultimeshInstanceSetColor, multimesh.id, r, [&] {
        return rs::MultimeshArgs().i64("index", index).floats("color", c.data(), c.size());
      });
    }
#endif
  }
}

void hook_multimesh_instance_set_custom_data(void *self, RID multimesh, int index,
                                             const Color *color) {
  OffmainGuard inflight;

  bump(kMultimeshInstanceSetCustomData);
  original<FnMultimeshSetColor>(kMultimeshInstanceSetCustomData)(self, multimesh, index, color);
  if (rs::registry_on()) {  // LAR2: the dummy drops instance setters (design O3)
    rs::registry_note_multimesh_instance_edit(multimesh.id);
  }
  if (streaming() && color != nullptr) {
    const rs2::Color4 c = to_color(*color);
    std::lock_guard<std::mutex> order(g_texture_order);
    if (!streaming()) return;  // LS3: re-checked under the order lock
    [[maybe_unused]] const rs::Mirror::MultimeshCall r =
        mirror().multimesh_instance_set_custom_data(multimesh.id, index, c, current_frame());
#if SCENEWIRE_DEV_PATHS
    if (mm_logging()) {
      mm_record(kMultimeshInstanceSetCustomData, multimesh.id, r, [&] {
        return rs::MultimeshArgs().i64("index", index).floats("color", c.data(), c.size());
      });
    }
#endif
  }
}

void hook_multimesh_set_custom_aabb(void *self, RID multimesh, const AABB *aabb) {
  OffmainGuard inflight;

  bump(kMultimeshSetCustomAabb);
  original<FnMeshSetCustomAabb>(kMultimeshSetCustomAabb)(self, multimesh, aabb);
  if (rs::registry_on() && aabb != nullptr) {
    rs::registry_note_multimesh_custom_aabb(
        multimesh.id, {aabb->position.x, aabb->position.y, aabb->position.z, aabb->size.x,
                       aabb->size.y, aabb->size.z});
  }
  if (streaming() && aabb != nullptr) {
    const std::array<float, 6> a = {aabb->position.x, aabb->position.y, aabb->position.z,
                                    aabb->size.x,     aabb->size.y,     aabb->size.z};
    std::lock_guard<std::mutex> order(g_texture_order);
    if (!streaming()) return;  // LS3: re-checked under the order lock
    [[maybe_unused]] const rs::Mirror::MultimeshCall r =
        mirror().multimesh_set_custom_aabb(multimesh.id, a, current_frame());
#if SCENEWIRE_DEV_PATHS
    if (mm_logging()) {
      mm_record(kMultimeshSetCustomAabb, multimesh.id, r,
                [&] { return rs::MultimeshArgs().floats("aabb", a.data(), a.size()); });
    }
#endif
  }
}

void hook_multimesh_set_buffer(void *self, RID multimesh, const Vector<float> *buffer) {
  OffmainGuard inflight;

  bump(kMultimeshSetBuffer);
  original<FnMultimeshSetBuffer>(kMultimeshSetBuffer)(self, multimesh, buffer);
  if (rs::registry_on()) {
    const int64_t n = buffer != nullptr ? buffer->size() : 0;
    rs::registry_note_multimesh_buffer(multimesh.id, static_cast<std::size_t>(n > 0 ? n : 0));
  }
  if (streaming()) {
    // The two-word Vector ABI (abi.h): CoW-shared, so a later caller write cannot change it.
    const int64_t n = buffer != nullptr ? buffer->size() : 0;
    const float *data = buffer != nullptr ? buffer->ptr() : nullptr;
    const std::size_t count = static_cast<std::size_t>(n > 0 ? n : 0);
    std::lock_guard<std::mutex> order(g_texture_order);
    if (!streaming()) return;  // LS3: re-checked under the order lock
    [[maybe_unused]] const rs::Mirror::MultimeshCall r =
        mirror().multimesh_set_buffer(multimesh.id, data, count, current_frame());
#if SCENEWIRE_DEV_PATHS
    if (mm_logging()) {
      mm_record(kMultimeshSetBuffer, multimesh.id, r,
                [&] { return rs::MultimeshArgs().buffer("floats", "sha256", data, count); });
    }
#endif
  }
}

void hook_multimesh_set_buffer_interpolated(void *self, RID multimesh, const Vector<float> *curr,
                                            const Vector<float> *prev) {
  OffmainGuard inflight;

  bump(kMultimeshSetBufferInterpolated);
  original<FnMultimeshSetBufferInterpolated>(kMultimeshSetBufferInterpolated)(self, multimesh,
                                                                              curr, prev);
  if (rs::registry_on()) {
    const int64_t n = curr != nullptr ? curr->size() : 0;
    rs::registry_note_multimesh_buffer(multimesh.id, static_cast<std::size_t>(n > 0 ? n : 0));
  }
  if (streaming()) {
    const int64_t n = curr != nullptr ? curr->size() : 0;
    const int64_t pn = prev != nullptr ? prev->size() : 0;
    const float *data = curr != nullptr ? curr->ptr() : nullptr;
#if SCENEWIRE_DEV_PATHS
    const float *prev_data = prev != nullptr ? prev->ptr() : nullptr;
#endif
    const std::size_t count = static_cast<std::size_t>(n > 0 ? n : 0);
    const std::size_t prev_count = static_cast<std::size_t>(pn > 0 ? pn : 0);
    std::lock_guard<std::mutex> order(g_texture_order);
    if (!streaming()) return;  // LS3: re-checked under the order lock
    [[maybe_unused]] const rs::Mirror::MultimeshCall r = mirror().multimesh_set_buffer_interpolated(
        multimesh.id, data, count, prev_count, current_frame());
#if SCENEWIRE_DEV_PATHS
    if (mm_logging()) {
      mm_record(kMultimeshSetBufferInterpolated, multimesh.id, r, [&] {
        return rs::MultimeshArgs()
            .buffer("floats", "sha256", data, count)
            .buffer("prev_floats", "prev_sha256", prev_data, prev_count);
      });
    }
#endif
  }
}

void hook_multimesh_set_physics_interpolated(void *self, RID multimesh, bool interpolated) {
  OffmainGuard inflight;

  bump(kMultimeshSetPhysicsInterpolated);
  original<FnRidBool>(kMultimeshSetPhysicsInterpolated)(self, multimesh, interpolated);
  if (streaming()) {
    std::lock_guard<std::mutex> order(g_texture_order);
    if (!streaming()) return;  // LS3: re-checked under the order lock
    [[maybe_unused]] const rs::Mirror::MultimeshCall r =
        mirror().multimesh_set_physics_interpolated(multimesh.id, interpolated, current_frame());
#if SCENEWIRE_DEV_PATHS
    if (mm_logging()) {
      mm_record(kMultimeshSetPhysicsInterpolated, multimesh.id, r,
                [&] { return rs::MultimeshArgs().boolean("interpolated", interpolated); });
    }
#endif
  }
}

void hook_multimesh_set_visible_instances(void *self, RID multimesh, int visible) {
  OffmainGuard inflight;

  bump(kMultimeshSetVisibleInstances);
  original<FnRidInt>(kMultimeshSetVisibleInstances)(self, multimesh, visible);
  if (rs::registry_on()) {
    rs::registry_note_multimesh_visible(multimesh.id, visible);
  }
  if (streaming()) {
    std::lock_guard<std::mutex> order(g_texture_order);
    if (!streaming()) return;  // LS3: re-checked under the order lock
    [[maybe_unused]] const rs::Mirror::MultimeshCall r =
        mirror().multimesh_set_visible_instances(multimesh.id, visible, current_frame());
#if SCENEWIRE_DEV_PATHS
    if (mm_logging()) {
      mm_record(kMultimeshSetVisibleInstances, multimesh.id, r,
                [&] { return rs::MultimeshArgs().i64("visible", visible); });
    }
#endif
  }
}

#if SCENEWIRE_DEV_PATHS
template <typename MakeArgs>
void pt_record(HookId id, uint64_t rid, const rs::Mirror::ParticlesCall &r,
               const MakeArgs &make_args, const char *call = nullptr) {
  g_pt_seen[id].fetch_add(1, std::memory_order_relaxed);
  if (r.accepted && !r.omitted) {
    g_pt_accepted[id].fetch_add(1, std::memory_order_relaxed);
  }
  if (r.changed) {
    g_pt_changed[id].fetch_add(1, std::memory_order_relaxed);
  }
  if (log_active() && resources().wants_lines()) {
    const auto args = make_args();  // before the context, as in mm_record
    resources().particles_call(tap_context(), call != nullptr ? call : hook_name(id), rid, r.id,
                               r.accepted, r.version, args, r.omitted);
  }
}
#endif

// a particles setter the mirror taps, recorded in the
// registry's form (RegistryParticlesOp), armed or not. Only when registry_on(). The float slots are
// the mirror's own (Mirror::particles_float_slots); the events (restart, emit, request_process)
// are simulation state and record nothing.
void registry_particles(uint64_t rid, PtOp op, const rs::Mirror::ParticlesArgs &a) {
  using R = rs::RegistryParticlesOp;
  R r = R::Mode;
  switch (op) {
  case PtOp::SetMode: r = R::Mode; break;
  case PtOp::SetEmitting: r = R::Emitting; break;
  case PtOp::SetAmount: r = R::Amount; break;
  case PtOp::SetOneShot: r = R::OneShot; break;
  case PtOp::SetUseLocalCoordinates: r = R::Local; break;
  case PtOp::SetFixedFps: r = R::FixedFps; break;
  case PtOp::SetInterpolate: r = R::Interpolate; break;
  case PtOp::SetFractionalDelta: r = R::FractionalDelta; break;
  case PtOp::SetTransformAlign: r = R::TransformAlign; break;
  case PtOp::SetDrawOrder: r = R::DrawOrder; break;
  case PtOp::SetSeed: r = R::Seed; break;
  case PtOp::SetProcessMaterial: r = R::ProcessMaterial; break;
  case PtOp::SetSubemitter: r = R::Subemitter; break;
  case PtOp::SetDrawPasses: r = R::DrawPasses; break;
  case PtOp::SetDrawPassMesh: r = R::DrawPassMesh; break;
  case PtOp::SetTrails:
    rs::registry_note_particles(rid, R::Trails, a.i, 0, a.f.data(), a.f.size());
    return;
  case PtOp::SetTrailBindPoses:
    rs::registry_note_particles(rid, R::TrailBindPoses, 0, 0, a.f.data(), a.f.size());
    return;
  default: {
    std::size_t at = 0;
    std::size_t count = 0;
    if (rs::Mirror::particles_float_slots(op, &at, &count) && a.f.size() >= count) {
      rs::registry_note_particles(rid, R::Floats, static_cast<int64_t>(at), 0, a.f.data(), count);
    }
    return;
  }
  }
  rs::registry_note_particles(rid, r, a.i, a.rid, nullptr, 0);
}

// One setter: forward, then the registry (LAR5), the mirror and the log line.
#if SCENEWIRE_DEV_PATHS
#define GRC_PARTICLES_LOG_ARGS(...) , [&] { return __VA_ARGS__; }
#else
#define GRC_PARTICLES_LOG_ARGS(...)
#endif

#if SCENEWIRE_DEV_PATHS
template <typename MakeArgs>
void pt_tap(HookId id, RID particles, PtOp op, const rs::Mirror::ParticlesArgs &args,
            const MakeArgs &make_args) {
#else
void pt_tap(HookId, RID particles, PtOp op, const rs::Mirror::ParticlesArgs &args) {
#endif
  if (rs::registry_on()) {
    registry_particles(particles.id, op, args);
  }
  if (!streaming()) {
    return;
  }
  std::lock_guard<std::mutex> order(g_texture_order);
  if (!streaming()) return;  // LS3: re-checked under the order lock
  [[maybe_unused]] const rs::Mirror::ParticlesCall r = mirror().particles_call(particles.id, op, args,
                                                              current_frame());
#if SCENEWIRE_DEV_PATHS
  pt_record(id, particles.id, r, make_args);
#endif
}

rs::Mirror::ParticlesArgs pt_int(int64_t v) {
  rs::Mirror::ParticlesArgs a;
  a.i = v;
  return a;
}

rs::Mirror::ParticlesArgs pt_floats(const float *v, std::size_t n) {
  rs::Mirror::ParticlesArgs a;
  a.f.assign(v, v + n);
  return a;
}

RID hook_particles_create(void *self) {
  OffmainGuard inflight;

  bump(kParticlesCreate);
  const RID engine = original<FnCreate>(kParticlesCreate)(self);
  // The headless RID shim (rs_particles_shim.h): a RID() result becomes a private RID.
  RID result = engine;
  result.id = rs::particles_shim().on_create(engine.id);
  registry_create(result.id, rs::RegistryKind::Particles);
  if (streaming()) {
    std::lock_guard<std::mutex> order(g_texture_order);
    if (!streaming()) return result;  // LS3: re-checked under the order lock
    [[maybe_unused]] const rs::Mirror::ParticlesCall r = mirror().particles_create(result.id, current_frame());
#if SCENEWIRE_DEV_PATHS
    pt_record(kParticlesCreate, result.id, r, [&] { return rs::MultimeshArgs(); });
#endif
  }
  return result;
}

void hook_particles_set_mode(void *self, RID p, int32_t mode) {
  OffmainGuard inflight;

  bump(kParticlesSetMode);
  original<FnRidEnum>(kParticlesSetMode)(self, p, mode);
  pt_tap(kParticlesSetMode, p, PtOp::SetMode, pt_int(mode)
         GRC_PARTICLES_LOG_ARGS(rs::MultimeshArgs().i64("mode", mode)));
}

void hook_particles_set_emitting(void *self, RID p, bool enable) {
  OffmainGuard inflight;

  bump(kParticlesSetEmitting);
  original<FnRidBool>(kParticlesSetEmitting)(self, p, enable);
  pt_tap(kParticlesSetEmitting, p, PtOp::SetEmitting, pt_int(enable ? 1 : 0)
         GRC_PARTICLES_LOG_ARGS(rs::MultimeshArgs().boolean("enable", enable)));
}

void hook_particles_set_amount(void *self, RID p, int amount) {
  OffmainGuard inflight;

  bump(kParticlesSetAmount);
  original<FnRidInt>(kParticlesSetAmount)(self, p, amount);
  pt_tap(kParticlesSetAmount, p, PtOp::SetAmount, pt_int(amount)
         GRC_PARTICLES_LOG_ARGS(rs::MultimeshArgs().i64("amount", amount)));
}

void hook_particles_set_amount_ratio(void *self, RID p, float ratio) {
  OffmainGuard inflight;

  bump(kParticlesSetAmountRatio);
  original<FnRidFloat>(kParticlesSetAmountRatio)(self, p, ratio);
  pt_tap(kParticlesSetAmountRatio, p, PtOp::SetAmountRatio, pt_floats(&ratio, 1)
         GRC_PARTICLES_LOG_ARGS(rs::MultimeshArgs().f32("amount_ratio", ratio)));
}

void hook_particles_set_lifetime(void *self, RID p, double lifetime) {
  OffmainGuard inflight;

  bump(kParticlesSetLifetime);
  original<FnRidDouble>(kParticlesSetLifetime)(self, p, lifetime);
  const float f = static_cast<float>(lifetime);  // the wire's float32 rounding (to nearest)
  pt_tap(kParticlesSetLifetime, p, PtOp::SetLifetime, pt_floats(&f, 1)
         GRC_PARTICLES_LOG_ARGS(rs::MultimeshArgs().f32("lifetime", f)));
}

void hook_particles_set_one_shot(void *self, RID p, bool one_shot) {
  OffmainGuard inflight;

  bump(kParticlesSetOneShot);
  original<FnRidBool>(kParticlesSetOneShot)(self, p, one_shot);
  pt_tap(kParticlesSetOneShot, p, PtOp::SetOneShot, pt_int(one_shot ? 1 : 0)
         GRC_PARTICLES_LOG_ARGS(rs::MultimeshArgs().boolean("one_shot", one_shot)));
}

void hook_particles_set_pre_process_time(void *self, RID p, double time) {
  OffmainGuard inflight;

  bump(kParticlesSetPreProcessTime);
  original<FnRidDouble>(kParticlesSetPreProcessTime)(self, p, time);
  const float f = static_cast<float>(time);
  pt_tap(kParticlesSetPreProcessTime, p, PtOp::SetPreProcessTime, pt_floats(&f, 1)
         GRC_PARTICLES_LOG_ARGS(rs::MultimeshArgs().f32("time", f)));
}

void hook_particles_request_process_time(void *self, RID p, float time) {
  OffmainGuard inflight;

  bump(kParticlesRequestProcessTime);
  original<FnRidFloat>(kParticlesRequestProcessTime)(self, p, time);
  pt_tap(kParticlesRequestProcessTime, p, PtOp::RequestProcessTime, pt_floats(&time, 1)
         GRC_PARTICLES_LOG_ARGS(rs::MultimeshArgs().f32("request_process_time", time)));
}

// 4.7.2 adds a residual time, which the wire does not carry: the request is streamed as ever
// and a nonzero residual is counted.
void hook_particles_request_process_time_residual(void *self, RID p, float time, float residual) {
  OffmainGuard inflight;

  bump(kParticlesRequestProcessTime);
  original<FnRidFloatFloat>(kParticlesRequestProcessTime)(self, p, time, residual);
  if (residual != 0.0f) {
    g_particle_residual_nonzero.fetch_add(1, std::memory_order_relaxed);
  }
  pt_tap(kParticlesRequestProcessTime, p, PtOp::RequestProcessTime, pt_floats(&time, 1)
         GRC_PARTICLES_LOG_ARGS(rs::MultimeshArgs().f32("request_process_time", time)));
}

void hook_particles_set_explosiveness_ratio(void *self, RID p, float ratio) {
  OffmainGuard inflight;

  bump(kParticlesSetExplosivenessRatio);
  original<FnRidFloat>(kParticlesSetExplosivenessRatio)(self, p, ratio);
  pt_tap(kParticlesSetExplosivenessRatio, p, PtOp::SetExplosivenessRatio, pt_floats(&ratio, 1)
         GRC_PARTICLES_LOG_ARGS(rs::MultimeshArgs().f32("ratio", ratio)));
}

void hook_particles_set_randomness_ratio(void *self, RID p, float ratio) {
  OffmainGuard inflight;

  bump(kParticlesSetRandomnessRatio);
  original<FnRidFloat>(kParticlesSetRandomnessRatio)(self, p, ratio);
  pt_tap(kParticlesSetRandomnessRatio, p, PtOp::SetRandomnessRatio, pt_floats(&ratio, 1)
         GRC_PARTICLES_LOG_ARGS(rs::MultimeshArgs().f32("ratio", ratio)));
}

void hook_particles_set_custom_aabb(void *self, RID p, const AABB *aabb) {
  OffmainGuard inflight;

  bump(kParticlesSetCustomAabb);
  original<FnMeshSetCustomAabb>(kParticlesSetCustomAabb)(self, p, aabb);
  if (aabb != nullptr) {
    const float a[6] = {aabb->position.x, aabb->position.y, aabb->position.z,
                        aabb->size.x,     aabb->size.y,     aabb->size.z};
    pt_tap(kParticlesSetCustomAabb, p, PtOp::SetCustomAabb, pt_floats(a, 6)
         GRC_PARTICLES_LOG_ARGS(rs::MultimeshArgs().floats("aabb", a, 6)));
  }
}

void hook_particles_set_speed_scale(void *self, RID p, double scale) {
  OffmainGuard inflight;

  bump(kParticlesSetSpeedScale);
  original<FnRidDouble>(kParticlesSetSpeedScale)(self, p, scale);
  const float f = static_cast<float>(scale);
  pt_tap(kParticlesSetSpeedScale, p, PtOp::SetSpeedScale, pt_floats(&f, 1)
         GRC_PARTICLES_LOG_ARGS(rs::MultimeshArgs().f32("scale", f)));
}

void hook_particles_set_use_local_coordinates(void *self, RID p, bool enable) {
  OffmainGuard inflight;

  bump(kParticlesSetUseLocalCoordinates);
  original<FnRidBool>(kParticlesSetUseLocalCoordinates)(self, p, enable);
  pt_tap(kParticlesSetUseLocalCoordinates, p, PtOp::SetUseLocalCoordinates,
         pt_int(enable ? 1 : 0)
         GRC_PARTICLES_LOG_ARGS(rs::MultimeshArgs().boolean("enable", enable)));
}

void hook_particles_set_process_material(void *self, RID p, RID material) {
  OffmainGuard inflight;

  bump(kParticlesSetProcessMaterial);
  original<FnSetMaterial>(kParticlesSetProcessMaterial)(self, p, material);
  if (rs::registry_on()) {
    rs::registry_note_particles(p.id, rs::RegistryParticlesOp::ProcessMaterial, 0, material.id,
                                nullptr, 0);  // LAR5
  }
  if (streaming()) {
    rs::Mirror::ParticlesArgs a;
    a.rid = material.id;
    // LAR5: a registered pre-arm process material is adopted before the call is recorded (the
    // reference site; never unknown-material).
    if (rs::registry_on() && material.id != 0) {
      rs::materialize(material.id, rs::RefKind::ProcessMaterial);
    }
    std::lock_guard<std::mutex> order(g_texture_order);
    if (!streaming()) return;  // LS3: re-checked under the order lock
    [[maybe_unused]] const rs::Mirror::ParticlesCall r =
        mirror().particles_call(p.id, PtOp::SetProcessMaterial, a, current_frame());
#if SCENEWIRE_DEV_PATHS
    pt_record(kParticlesSetProcessMaterial, p.id, r, [&] {
      return rs::MultimeshArgs().id("material", r.ref_id).rid("material_rid", material.id);
    });
#endif
  }
}

void hook_particles_set_fixed_fps(void *self, RID p, int fps) {
  OffmainGuard inflight;

  bump(kParticlesSetFixedFps);
  original<FnRidInt>(kParticlesSetFixedFps)(self, p, fps);
  pt_tap(kParticlesSetFixedFps, p, PtOp::SetFixedFps, pt_int(fps)
         GRC_PARTICLES_LOG_ARGS(rs::MultimeshArgs().i64("fps", fps)));
}

void hook_particles_set_interpolate(void *self, RID p, bool enable) {
  OffmainGuard inflight;

  bump(kParticlesSetInterpolate);
  original<FnRidBool>(kParticlesSetInterpolate)(self, p, enable);
  pt_tap(kParticlesSetInterpolate, p, PtOp::SetInterpolate, pt_int(enable ? 1 : 0)
         GRC_PARTICLES_LOG_ARGS(rs::MultimeshArgs().boolean("enable", enable)));
}

void hook_particles_set_fractional_delta(void *self, RID p, bool enable) {
  OffmainGuard inflight;

  bump(kParticlesSetFractionalDelta);
  original<FnRidBool>(kParticlesSetFractionalDelta)(self, p, enable);
  pt_tap(kParticlesSetFractionalDelta, p, PtOp::SetFractionalDelta, pt_int(enable ? 1 : 0)
         GRC_PARTICLES_LOG_ARGS(rs::MultimeshArgs().boolean("enable", enable)));
}

void hook_particles_set_collision_base_size(void *self, RID p, float size) {
  OffmainGuard inflight;

  bump(kParticlesSetCollisionBaseSize);
  original<FnRidFloat>(kParticlesSetCollisionBaseSize)(self, p, size);
  pt_tap(kParticlesSetCollisionBaseSize, p, PtOp::SetCollisionBaseSize, pt_floats(&size, 1)
         GRC_PARTICLES_LOG_ARGS(rs::MultimeshArgs().f32("size", size)));
}

void hook_particles_set_seed(void *self, RID p, uint32_t seed) {
  OffmainGuard inflight;

  bump(kParticlesSetSeed);
  original<FnRidU32>(kParticlesSetSeed)(self, p, seed);
  pt_tap(kParticlesSetSeed, p, PtOp::SetSeed, pt_int(seed)
         GRC_PARTICLES_LOG_ARGS(rs::MultimeshArgs().i64("seed", seed)));
}

void hook_particles_set_transform_align(void *self, RID p, int32_t align) {
  OffmainGuard inflight;

  bump(kParticlesSetTransformAlign);
  original<FnRidEnum>(kParticlesSetTransformAlign)(self, p, align);
  pt_tap(kParticlesSetTransformAlign, p, PtOp::SetTransformAlign, pt_int(align)
         GRC_PARTICLES_LOG_ARGS(rs::MultimeshArgs().i64("transform_align", align)));
}

void hook_particles_set_trails(void *self, RID p, bool enable, float length) {
  OffmainGuard inflight;

  bump(kParticlesSetTrails);
  original<FnParticlesSetTrails>(kParticlesSetTrails)(self, p, enable, length);
  rs::Mirror::ParticlesArgs a = pt_floats(&length, 1);
  a.i = enable ? 1 : 0;
  pt_tap(kParticlesSetTrails, p, PtOp::SetTrails, a
         GRC_PARTICLES_LOG_ARGS(rs::MultimeshArgs().boolean("enable", enable).f32("length_sec", length)));
}

void hook_particles_set_trail_bind_poses(void *self, RID p, const Vector<Transform3D> *poses) {
  OffmainGuard inflight;

  bump(kParticlesSetTrailBindPoses);
  original<FnParticlesSetTrailBindPoses>(kParticlesSetTrailBindPoses)(self, p, poses);
  const bool record = rs::registry_on();
  if (streaming() || record) {
    rs::Mirror::ParticlesArgs a;
    const int64_t n = poses != nullptr ? poses->size() : 0;
    for (int64_t i = 0; i < n; ++i) {
      const std::array<float, 12> t = xform3_floats(poses->ptr()[i]);
      a.f.insert(a.f.end(), t.begin(), t.end());
    }
    if (record) {
      registry_particles(p.id, PtOp::SetTrailBindPoses, a);  // LAR5
    }
    if (!streaming()) {
      return;
    }
    std::lock_guard<std::mutex> order(g_texture_order);
    if (!streaming()) return;  // LS3: re-checked under the order lock
    [[maybe_unused]] const rs::Mirror::ParticlesCall r =
        mirror().particles_call(p.id, PtOp::SetTrailBindPoses, a, current_frame());
#if SCENEWIRE_DEV_PATHS
    pt_record(kParticlesSetTrailBindPoses, p.id, r,
              [&] { return rs::MultimeshArgs().floats("bind_poses", a.f.data(), a.f.size()); });
#endif
  }
}

void hook_particles_request_process(void *self, RID p) {
  OffmainGuard inflight;

  bump(kParticlesRequestProcess);
  original<FnRidOnly>(kParticlesRequestProcess)(self, p);
  pt_tap(kParticlesRequestProcess, p, PtOp::RequestProcess, rs::Mirror::ParticlesArgs()
         GRC_PARTICLES_LOG_ARGS(rs::MultimeshArgs()));
}

void hook_particles_restart(void *self, RID p) {
  OffmainGuard inflight;

  bump(kParticlesRestart);
  original<FnRidOnly>(kParticlesRestart)(self, p);
  pt_tap(kParticlesRestart, p, PtOp::Restart, rs::Mirror::ParticlesArgs()
         GRC_PARTICLES_LOG_ARGS(rs::MultimeshArgs()));
}

void hook_particles_set_subemitter(void *self, RID p, RID sub) {
  OffmainGuard inflight;

  bump(kParticlesSetSubemitter);
  original<FnSetMaterial>(kParticlesSetSubemitter)(self, p, sub);
  if (rs::registry_on()) {
    rs::registry_note_particles(p.id, rs::RegistryParticlesOp::Subemitter, 0, sub.id, nullptr,
                                0);  // LAR5
  }
  if (streaming()) {
    rs::Mirror::ParticlesArgs a;
    a.rid = sub.id;
    std::lock_guard<std::mutex> order(g_texture_order);
    if (!streaming()) return;  // LS3: re-checked under the order lock
    [[maybe_unused]] const rs::Mirror::ParticlesCall r =
        mirror().particles_call(p.id, PtOp::SetSubemitter, a, current_frame());
#if SCENEWIRE_DEV_PATHS
    pt_record(kParticlesSetSubemitter, p.id, r, [&] {
      return rs::MultimeshArgs()
          .id("subemitter_particles", r.ref_id)
          .rid("subemitter_particles_rid", sub.id);
    });
#endif
  }
}

void hook_particles_emit(void *self, RID p, const Transform3D *transform, const Vector3 *velocity,
                         const Color *color, const Color *custom, uint32_t flags) {
  OffmainGuard inflight;

  bump(kParticlesEmit);
  original<FnParticlesEmit>(kParticlesEmit)(self, p, transform, velocity, color, custom, flags);
  if (streaming() && transform != nullptr && velocity != nullptr && color != nullptr &&
      custom != nullptr) {
    rs::Mirror::ParticlesArgs a;
    const std::array<float, 12> t = xform3_floats(*transform);
    a.f.assign(t.begin(), t.end());
    for (float v : {velocity->x, velocity->y, velocity->z, color->r, color->g, color->b, color->a,
                    custom->r, custom->g, custom->b, custom->a}) {
      a.f.push_back(v);
    }
    a.flags = flags;
    std::lock_guard<std::mutex> order(g_texture_order);
    if (!streaming()) return;  // LS3: re-checked under the order lock
    [[maybe_unused]] const rs::Mirror::ParticlesCall r =
        mirror().particles_call(p.id, PtOp::Emit, a, current_frame());
#if SCENEWIRE_DEV_PATHS
    pt_record(kParticlesEmit, p.id, r, [&] {
      return rs::MultimeshArgs()
          .floats("transform", a.f.data(), 12)
          .floats("velocity", a.f.data() + 12, 3)
          .floats("color", a.f.data() + 15, 4)
          .floats("custom", a.f.data() + 19, 4)
          .i64("emit_flags", flags)
          .i64("restarts", static_cast<int64_t>(r.restarts));
    });
#endif
  }
}

void hook_particles_set_draw_order(void *self, RID p, int32_t order_value) {
  OffmainGuard inflight;

  bump(kParticlesSetDrawOrder);
  original<FnRidEnum>(kParticlesSetDrawOrder)(self, p, order_value);
  pt_tap(kParticlesSetDrawOrder, p, PtOp::SetDrawOrder, pt_int(order_value)
         GRC_PARTICLES_LOG_ARGS(rs::MultimeshArgs().i64("order", order_value)));
}

void hook_particles_set_draw_passes(void *self, RID p, int count) {
  OffmainGuard inflight;

  bump(kParticlesSetDrawPasses);
  original<FnRidInt>(kParticlesSetDrawPasses)(self, p, count);
  pt_tap(kParticlesSetDrawPasses, p, PtOp::SetDrawPasses, pt_int(count)
         GRC_PARTICLES_LOG_ARGS(rs::MultimeshArgs().i64("count", count)));
}

void hook_particles_set_draw_pass_mesh(void *self, RID p, int pass, RID mesh) {
  OffmainGuard inflight;

  bump(kParticlesSetDrawPassMesh);
  rs::materialize(mesh.id, rs::RefKind::Mesh);  // G8r: a pre-arm mesh is adopted at first reference
  original<FnParticlesSetDrawPassMesh>(kParticlesSetDrawPassMesh)(self, p, pass, mesh);
  if (rs::registry_on()) {
    rs::registry_note_particles(p.id, rs::RegistryParticlesOp::DrawPassMesh, pass, mesh.id,
                                nullptr, 0);  // LAR5
  }
  if (streaming()) {
    rs::Mirror::ParticlesArgs a;
    a.i = pass;
    a.rid = mesh.id;
    std::lock_guard<std::mutex> order(g_texture_order);
    if (!streaming()) return;  // LS3: re-checked under the order lock
    [[maybe_unused]] const rs::Mirror::ParticlesCall r =
        mirror().particles_call(p.id, PtOp::SetDrawPassMesh, a, current_frame());
#if SCENEWIRE_DEV_PATHS
    pt_record(kParticlesSetDrawPassMesh, p.id, r, [&] {
      return rs::MultimeshArgs().i64("pass", pass).id("mesh", r.ref_id).rid("mesh_rid", mesh.id);
    });
#endif
  }
}

void hook_particles_set_emission_transform(void *self, RID p, const Transform3D *transform) {
  OffmainGuard inflight;

  bump(kParticlesSetEmissionTransform);
  original<FnParticlesSetTransform3d>(kParticlesSetEmissionTransform)(self, p, transform);
  if (transform != nullptr) {
    const std::array<float, 12> t = xform3_floats(*transform);
    pt_tap(kParticlesSetEmissionTransform, p, PtOp::SetEmissionTransform, pt_floats(t.data(), 12)
         GRC_PARTICLES_LOG_ARGS(rs::MultimeshArgs().floats("transform", t.data(), 12)));
  }
}

void hook_particles_set_emitter_velocity(void *self, RID p, const Vector3 *velocity) {
  OffmainGuard inflight;

  bump(kParticlesSetEmitterVelocity);
  original<FnParticlesSetVector3>(kParticlesSetEmitterVelocity)(self, p, velocity);
  if (velocity != nullptr) {
    const float v[3] = {velocity->x, velocity->y, velocity->z};
    pt_tap(kParticlesSetEmitterVelocity, p, PtOp::SetEmitterVelocity, pt_floats(v, 3)
         GRC_PARTICLES_LOG_ARGS(rs::MultimeshArgs().floats("velocity", v, 3)));
  }
}

void hook_particles_set_interp_to_end(void *self, RID p, float interp) {
  OffmainGuard inflight;

  bump(kParticlesSetInterpToEnd);
  original<FnRidFloat>(kParticlesSetInterpToEnd)(self, p, interp);
  pt_tap(kParticlesSetInterpToEnd, p, PtOp::SetInterpToEnd, pt_floats(&interp, 1)
         GRC_PARTICLES_LOG_ARGS(rs::MultimeshArgs().f32("interp", interp)));
}

#if SCENEWIRE_DEV_PATHS
const char *hook_name(HookId id) { return kSpecs[id].name; }
#endif

#undef GRC_PARTICLES_LOG_ARGS
}  // namespace

namespace hooks_impl {

template <> void *thunk_ptr<kMultimeshCreate>() { return as_ptr(&AttachmentThunk<kMultimeshCreate, &hook_multimesh_create>::call); }
void *multimesh_allocate_data_direct_thunk() {
  return as_ptr(&AttachmentThunk<kMultimeshAllocateData, &hook_multimesh_allocate_data_direct>::call);
}
template <> void *thunk_ptr<kMultimeshAllocateData>() { return as_ptr(&AttachmentThunk<kMultimeshAllocateData, &hook_multimesh_allocate_data>::call); }
template <> void *thunk_ptr<kMultimeshSetMesh>() { return as_ptr(&AttachmentThunk<kMultimeshSetMesh, &hook_multimesh_set_mesh>::call); }
template <> void *thunk_ptr<kMultimeshInstanceSetTransform>() { return as_ptr(&AttachmentThunk<kMultimeshInstanceSetTransform, &hook_multimesh_instance_set_transform>::call); }
template <> void *thunk_ptr<kMultimeshInstanceSetTransform2d>() { return as_ptr(&AttachmentThunk<kMultimeshInstanceSetTransform2d, &hook_multimesh_instance_set_transform_2d>::call); }
template <> void *thunk_ptr<kMultimeshInstanceSetColor>() { return as_ptr(&AttachmentThunk<kMultimeshInstanceSetColor, &hook_multimesh_instance_set_color>::call); }
template <> void *thunk_ptr<kMultimeshInstanceSetCustomData>() { return as_ptr(&AttachmentThunk<kMultimeshInstanceSetCustomData, &hook_multimesh_instance_set_custom_data>::call); }
template <> void *thunk_ptr<kMultimeshSetCustomAabb>() { return as_ptr(&AttachmentThunk<kMultimeshSetCustomAabb, &hook_multimesh_set_custom_aabb>::call); }
template <> void *thunk_ptr<kMultimeshSetBuffer>() { return as_ptr(&AttachmentThunk<kMultimeshSetBuffer, &hook_multimesh_set_buffer>::call); }
template <> void *thunk_ptr<kMultimeshSetBufferInterpolated>() { return as_ptr(&AttachmentThunk<kMultimeshSetBufferInterpolated, &hook_multimesh_set_buffer_interpolated>::call); }
template <> void *thunk_ptr<kMultimeshSetPhysicsInterpolated>() { return as_ptr(&AttachmentThunk<kMultimeshSetPhysicsInterpolated, &hook_multimesh_set_physics_interpolated>::call); }
template <> void *thunk_ptr<kMultimeshSetVisibleInstances>() { return as_ptr(&AttachmentThunk<kMultimeshSetVisibleInstances, &hook_multimesh_set_visible_instances>::call); }
template <> void *thunk_ptr<kParticlesCreate>() { return as_ptr(&AttachmentThunk<kParticlesCreate, &hook_particles_create>::call); }
template <> void *thunk_ptr<kParticlesSetMode>() { return as_ptr(&AttachmentThunk<kParticlesSetMode, &hook_particles_set_mode>::call); }
template <> void *thunk_ptr<kParticlesSetEmitting>() { return as_ptr(&AttachmentThunk<kParticlesSetEmitting, &hook_particles_set_emitting>::call); }
template <> void *thunk_ptr<kParticlesSetAmount>() { return as_ptr(&AttachmentThunk<kParticlesSetAmount, &hook_particles_set_amount>::call); }
template <> void *thunk_ptr<kParticlesSetAmountRatio>() { return as_ptr(&AttachmentThunk<kParticlesSetAmountRatio, &hook_particles_set_amount_ratio>::call); }
template <> void *thunk_ptr<kParticlesSetLifetime>() { return as_ptr(&AttachmentThunk<kParticlesSetLifetime, &hook_particles_set_lifetime>::call); }
template <> void *thunk_ptr<kParticlesSetOneShot>() { return as_ptr(&AttachmentThunk<kParticlesSetOneShot, &hook_particles_set_one_shot>::call); }
template <> void *thunk_ptr<kParticlesSetPreProcessTime>() { return as_ptr(&AttachmentThunk<kParticlesSetPreProcessTime, &hook_particles_set_pre_process_time>::call); }
template <> void *thunk_ptr<kParticlesRequestProcessTime>() { return as_ptr(&AttachmentThunk<kParticlesRequestProcessTime, &hook_particles_request_process_time>::call); }
void *particles_request_process_time_residual_thunk() {
  return as_ptr(&AttachmentThunk<kParticlesRequestProcessTime,
                                 &hook_particles_request_process_time_residual>::call);
}
template <> void *thunk_ptr<kParticlesSetExplosivenessRatio>() { return as_ptr(&AttachmentThunk<kParticlesSetExplosivenessRatio, &hook_particles_set_explosiveness_ratio>::call); }
template <> void *thunk_ptr<kParticlesSetRandomnessRatio>() { return as_ptr(&AttachmentThunk<kParticlesSetRandomnessRatio, &hook_particles_set_randomness_ratio>::call); }
template <> void *thunk_ptr<kParticlesSetCustomAabb>() { return as_ptr(&AttachmentThunk<kParticlesSetCustomAabb, &hook_particles_set_custom_aabb>::call); }
template <> void *thunk_ptr<kParticlesSetSpeedScale>() { return as_ptr(&AttachmentThunk<kParticlesSetSpeedScale, &hook_particles_set_speed_scale>::call); }
template <> void *thunk_ptr<kParticlesSetUseLocalCoordinates>() { return as_ptr(&AttachmentThunk<kParticlesSetUseLocalCoordinates, &hook_particles_set_use_local_coordinates>::call); }
template <> void *thunk_ptr<kParticlesSetProcessMaterial>() { return as_ptr(&AttachmentThunk<kParticlesSetProcessMaterial, &hook_particles_set_process_material>::call); }
template <> void *thunk_ptr<kParticlesSetFixedFps>() { return as_ptr(&AttachmentThunk<kParticlesSetFixedFps, &hook_particles_set_fixed_fps>::call); }
template <> void *thunk_ptr<kParticlesSetInterpolate>() { return as_ptr(&AttachmentThunk<kParticlesSetInterpolate, &hook_particles_set_interpolate>::call); }
template <> void *thunk_ptr<kParticlesSetFractionalDelta>() { return as_ptr(&AttachmentThunk<kParticlesSetFractionalDelta, &hook_particles_set_fractional_delta>::call); }
template <> void *thunk_ptr<kParticlesSetCollisionBaseSize>() { return as_ptr(&AttachmentThunk<kParticlesSetCollisionBaseSize, &hook_particles_set_collision_base_size>::call); }
template <> void *thunk_ptr<kParticlesSetSeed>() { return as_ptr(&AttachmentThunk<kParticlesSetSeed, &hook_particles_set_seed>::call); }
template <> void *thunk_ptr<kParticlesSetTransformAlign>() { return as_ptr(&AttachmentThunk<kParticlesSetTransformAlign, &hook_particles_set_transform_align>::call); }
template <> void *thunk_ptr<kParticlesSetTrails>() { return as_ptr(&AttachmentThunk<kParticlesSetTrails, &hook_particles_set_trails>::call); }
template <> void *thunk_ptr<kParticlesSetTrailBindPoses>() { return as_ptr(&AttachmentThunk<kParticlesSetTrailBindPoses, &hook_particles_set_trail_bind_poses>::call); }
template <> void *thunk_ptr<kParticlesRequestProcess>() { return as_ptr(&AttachmentThunk<kParticlesRequestProcess, &hook_particles_request_process>::call); }
template <> void *thunk_ptr<kParticlesRestart>() { return as_ptr(&AttachmentThunk<kParticlesRestart, &hook_particles_restart>::call); }
template <> void *thunk_ptr<kParticlesSetSubemitter>() { return as_ptr(&AttachmentThunk<kParticlesSetSubemitter, &hook_particles_set_subemitter>::call); }
template <> void *thunk_ptr<kParticlesEmit>() { return as_ptr(&AttachmentThunk<kParticlesEmit, &hook_particles_emit>::call); }
template <> void *thunk_ptr<kParticlesSetDrawOrder>() { return as_ptr(&AttachmentThunk<kParticlesSetDrawOrder, &hook_particles_set_draw_order>::call); }
template <> void *thunk_ptr<kParticlesSetDrawPasses>() { return as_ptr(&AttachmentThunk<kParticlesSetDrawPasses, &hook_particles_set_draw_passes>::call); }
template <> void *thunk_ptr<kParticlesSetDrawPassMesh>() { return as_ptr(&AttachmentThunk<kParticlesSetDrawPassMesh, &hook_particles_set_draw_pass_mesh>::call); }
template <> void *thunk_ptr<kParticlesSetEmissionTransform>() { return as_ptr(&AttachmentThunk<kParticlesSetEmissionTransform, &hook_particles_set_emission_transform>::call); }
template <> void *thunk_ptr<kParticlesSetEmitterVelocity>() { return as_ptr(&AttachmentThunk<kParticlesSetEmitterVelocity, &hook_particles_set_emitter_velocity>::call); }
template <> void *thunk_ptr<kParticlesSetInterpToEnd>() { return as_ptr(&AttachmentThunk<kParticlesSetInterpToEnd, &hook_particles_set_interp_to_end>::call); }
}  // namespace hooks_impl

}  // namespace grc

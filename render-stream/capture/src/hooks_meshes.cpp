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
#include "rs_skeleton_shim.h"

#include <optional>

namespace grc {

namespace {
//    417: virtual void mesh_add_surface(RID, const SurfaceData &) = 0;
using FnMeshAddSurface = void (*)(void *, RID, const SurfaceDataPrefix *);
//    429: virtual void mesh_surface_update_vertex_region(RID, int, int, const Vector<uint8_t> &) = 0;
//    430: virtual void mesh_surface_update_attribute_region(RID, int, int,
//                                                          const Vector<uint8_t> &) = 0;
using FnMeshUpdateRegion = void (*)(void *, RID, int, int, const Vector<uint8_t> *);
//
// --- calibrator 6 (optional): clip_ignore (typed until G5d, a /4 command
// since) -----------------------------------------------------------------------------------
//
//   1595: virtual void canvas_item_add_clip_ignore(RID p_item, bool p_ignore) = 0;
//         (FnRidBool: the same ABI as canvas_item_set_clip)
//
// --- calibrator 7 (optional): -- two silent holes closed
// (draw_multiline / draw_dashed_line's canvas_item_add_multiline, and a loaded ArrayMesh's
// mesh_create_from_surfaces), typed refusals (particles, animation slice, skeleton attach), and
// the remaining mesh region/removal hooks ---------------------------------------------------
//
//    396: virtual RID mesh_create_from_surfaces(const Vector<SurfaceData> &, int) = 0;
using FnMeshCreateFromSurfaces = RID (*)(void *, const Vector<SurfaceDataPrefix> *, int32_t);

template <typename Surface>
SurfaceView surface_view(const Surface &sd) {
  SurfaceView v;
  v.primitive = sd.primitive;
  v.format = sd.format;
  v.vertex_count = sd.vertex_count;
  v.index_count = sd.index_count;
  v.aabb = sd.aabb;
  if constexpr (requires { sd.uv_scale; }) v.uv_scale = sd.uv_scale;
  v.vertex = sd.vertex_data.ptr();
  v.vertex_bytes = static_cast<size_t>(sd.vertex_data.size());
  v.attribute = sd.attribute_data.ptr();
  v.attribute_bytes = static_cast<size_t>(sd.attribute_data.size());
  v.skin = sd.skin_data.ptr();
  v.skin_bytes = static_cast<size_t>(sd.skin_data.size());
  v.index = sd.index_data.ptr();
  v.index_bytes = static_cast<size_t>(sd.index_data.size());
  v.blend_shape_bytes = sd.blend_shape_data.size();
  return v;
}

void assign_bytes(std::vector<uint8_t> *out, const uint8_t *data, size_t size) {
  if (data == nullptr || size == 0) {
    out->clear();
    return;
  }
  out->assign(data, data + size);
}

rs::MeshSurfaceCopy copy_mesh_surface(const SurfaceView &sd, MeshSurfaceBuffer *buffer,
                                      rs::PayloadPtr *payload_out) {
  rs::MeshSurfaceCopy copy;
  copy.primitive = sd.primitive;
  copy.format = sd.format;
  copy.vertex_count = sd.vertex_count;
  copy.index_count = sd.index_count;

  rs::SurfaceFacts facts;
  facts.primitive = sd.primitive;
  facts.format = sd.format;
  facts.vertex_data_bytes = static_cast<int64_t>(sd.vertex_bytes);
  facts.attribute_data_bytes = static_cast<int64_t>(sd.attribute_bytes);
  facts.skin_data_bytes = static_cast<int64_t>(sd.skin_bytes);
  facts.index_data_bytes = static_cast<int64_t>(sd.index_bytes);
  facts.vertex_count = sd.vertex_count;
  facts.index_count = sd.index_count;
  facts.blend_shape_data_bytes = sd.blend_shape_bytes;
  const rs::SurfaceClassification classification = rs::classify_surface(facts);

  buffer->ok = false;
  buffer->primitive = sd.primitive;
  buffer->format = sd.format;
  buffer->vertex_count = sd.vertex_count;
  buffer->index_count = sd.index_count;
  buffer->aabb = sd.aabb;
  buffer->uv_scale = sd.uv_scale;
  buffer->source_format = 0;
  buffer->vertex_data.clear();
  buffer->attribute_data.clear();
  buffer->skin_data.clear();
  buffer->index_data.clear();
  payload_out->reset();
  if (!classification.ok) {
    copy.status = "unsupported";
    copy.reason = classification.reason;
    return copy;
  }

  // What the payload holds: the engine's surface, or its conversion (rs_mesh_payload.h).
  rs::SurfaceArrays arrays;
  uint64_t format = sd.format;
  AABB aabb = sd.aabb;
  size_t vertex_bytes = sd.vertex_bytes;
  size_t attribute_bytes = sd.attribute_bytes;
  if (classification.convert) {
    if (!rs::read_surface(sd.format, sd.vertex_count, sd.index_count,
                          {sd.vertex, sd.vertex_bytes}, {sd.attribute, sd.attribute_bytes},
                          {sd.skin, sd.skin_bytes}, {sd.index, sd.index_bytes}, &arrays)) {
      copy.status = "unsupported";
      copy.reason = "mesh-format";
      return copy;
    }
    format = rs::converted_format(sd.format);
    aabb = rs::converted_aabb(sd.aabb);
    vertex_bytes = static_cast<size_t>(sd.vertex_count) * rs::kConvertedPositionStride;
    attribute_bytes =
        static_cast<size_t>(sd.vertex_count) * rs::converted_attribute_stride(sd.format);
  }

  const std::string meta = rs::payload_meta(
      sd.primitive, format, sd.vertex_count, sd.index_count, static_cast<int64_t>(vertex_bytes),
      static_cast<int64_t>(attribute_bytes), static_cast<int64_t>(sd.skin_bytes),
      static_cast<int64_t>(sd.index_bytes));
  const uint64_t data_bytes = static_cast<uint64_t>(vertex_bytes) +
                              static_cast<uint64_t>(attribute_bytes) +
                              static_cast<uint64_t>(sd.skin_bytes) +
                              static_cast<uint64_t>(sd.index_bytes);
  if (rs::mesh_payload_size(meta, data_bytes) > g_resource_policy.max_payload_bytes) {
    copy.status = "unsupported";
    copy.reason = "payload-too-large";
    return copy;
  }
  buffer->payload_data_offset = static_cast<size_t>(rs::mesh_payload_size(meta, 0));

  const uint64_t t0 = now_ns();
  if (classification.convert) {
    copy.format = buffer->format = format;
    buffer->aabb = aabb;
    buffer->source_format = sd.format;
    rs::convert_arrays(arrays, &buffer->vertex_data, &buffer->attribute_data);
  } else {
    assign_bytes(&buffer->vertex_data, sd.vertex, sd.vertex_bytes);
    assign_bytes(&buffer->attribute_data, sd.attribute, sd.attribute_bytes);
  }
  assign_bytes(&buffer->skin_data, sd.skin, sd.skin_bytes);
  assign_bytes(&buffer->index_data, sd.index, sd.index_bytes);
  auto payload = std::make_shared<rs::PayloadBytes>(rs::encode_payload(
      sd.primitive, format, sd.vertex_count, sd.index_count, aabb, sd.uv_scale,
      buffer->vertex_data.data(), buffer->vertex_data.size(), buffer->attribute_data.data(),
      buffer->attribute_data.size(), buffer->skin_data.data(), buffer->skin_data.size(),
      buffer->index_data.data(), buffer->index_data.size()));
  const uint64_t t1 = now_ns();
  copy.hash = sha256_hex(payload->data(), payload->size());
  const uint64_t t2 = now_ns();
  copy.status = "ok";
  copy.copy_ns = static_cast<int64_t>(t1 - t0);
  copy.hash_ns = static_cast<int64_t>(t2 - t1);
  buffer->ok = true;
  *payload_out = std::move(payload);
  return copy;
}

template <typename Surface>
rs::MeshSurfaceCopy copy_mesh_surface(const Surface &sd, MeshSurfaceBuffer *buffer,
                                      rs::PayloadPtr *payload_out) {
  return copy_mesh_surface(surface_view(sd), buffer, payload_out);
}

// Re-encodes and re-hashes a surface already in `buffer` (whole payload, D6): used after a region
// update is applied in place. `buffer.ok` must already be true (a refused surface is never
// re-hashed; its region updates are "version + 1 only"). The new payload goes to `payload_out`
// (G5e: the mirror's new surface version).
rs::MeshSurfaceCopy rehash_mesh_surface(const MeshSurfaceBuffer &buffer,
                                        rs::PayloadPtr *payload_out) {
  rs::MeshSurfaceCopy copy;
  copy.primitive = buffer.primitive;
  copy.format = buffer.format;
  copy.vertex_count = buffer.vertex_count;
  copy.index_count = buffer.index_count;
  const uint64_t t0 = now_ns();
  auto payload = std::make_shared<rs::PayloadBytes>(rs::encode_payload(
      buffer.primitive, buffer.format, buffer.vertex_count, buffer.index_count, buffer.aabb,
      buffer.uv_scale, buffer.vertex_data.data(), buffer.vertex_data.size(),
      buffer.attribute_data.data(), buffer.attribute_data.size(), buffer.skin_data.data(),
      buffer.skin_data.size(), buffer.index_data.data(), buffer.index_data.size()));
  const uint64_t t1 = now_ns();
  copy.hash = sha256_hex(payload->data(), payload->size());
  const uint64_t t2 = now_ns();
  copy.status = "ok";
  copy.copy_ns = static_cast<int64_t>(t1 - t0);
  copy.hash_ns = static_cast<int64_t>(t2 - t1);
  *payload_out = std::move(payload);
  return copy;
}

RID hook_skeleton_create(void *self) {
  OffmainGuard inflight;
  bump(kSkeletonCreate);
  RID result = original<FnCreate>(kSkeletonCreate)(self);
  result.id = rs::skeleton_shim().on_create(result.id);
  if (!inflight.standby() && streaming()) mirror().skeleton_create(result.id);
  return result;
}

void hook_skeleton_allocate_data(void *self, RID rid, int count, bool two_d) {
  OffmainGuard inflight;
  bump(kSkeletonAllocate);
  if (!inflight.standby() && streaming()) mirror().skeleton_allocate(rid.id, count, two_d);
  original<decltype(&hook_skeleton_allocate_data)>(kSkeletonAllocate)(self, rid, count, two_d);
}

void hook_skeleton_bone_set_transform_2d(void *self, RID rid, int bone, const Transform2D *value) {
  OffmainGuard inflight;
  bump(kSkeletonBone);
  if (!inflight.standby() && streaming() && value) {
    float floats[6];
    std::memcpy(floats, value, sizeof(floats));
    mirror().skeleton_bones(rid.id, &bone, floats, 1);
  }
  original<decltype(&hook_skeleton_bone_set_transform_2d)>(kSkeletonBone)(self, rid, bone, value);
}

void hook_skeleton_set_base_transform_2d(void *self, RID rid, const Transform2D *value) {
  OffmainGuard inflight;
  bump(kSkeletonBase);
  if (!inflight.standby() && streaming() && value) {
    float floats[6];
    std::memcpy(floats, value, sizeof(floats));
    mirror().skeleton_base(rid.id, floats);
  }
  original<decltype(&hook_skeleton_set_base_transform_2d)>(kSkeletonBase)(self, rid, value);
}

void hook_skeleton_set_bone_transforms_2d(void *self, RID rid, const Vector<int32_t> *bones,
                                          const Vector<float> *values) {
  OffmainGuard inflight;
  bump(kSkeletonBatch);
  if (!inflight.standby() && streaming() && bones && values && values->size() % 6 == 0 &&
      values->size() / 6 == bones->size() && bones->size() > 0)
    mirror().skeleton_bones(rid.id, bones->ptr(), values->ptr(), bones->size());
  original<decltype(&hook_skeleton_set_bone_transforms_2d)>(kSkeletonBatch)(self, rid, bones, values);
}

RID hook_mesh_create(void *self) {
  OffmainGuard inflight;

  bump(kMeshCreate);
  const RID result = original<FnCreate>(kMeshCreate)(self);
  registry_create(result.id, rs::RegistryKind::Mesh);
  log_entry(&g_mesh_creates, rids(result.id));
  const bool logging = log_active();
  if (logging) {
    std::lock_guard<std::mutex> order(g_texture_order);
    const bool omit = omitted("mesh_create");
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!omit && log_active()) {  // LS3: re-checked under the lock
      g_mesh_buffers[result.id];  // an empty surface list, value-initialized
    }
    if (streaming()) {
      mirror().mesh_create(result.id, current_frame());  // G5e: the mesh table (omit-op inside)
    }
    resources().mesh_create(tap_context(), result.id, omit);
  }
  return result;
}

template <typename Surface>
GRC_HOOK_INLINE void record_mesh_add_surface(RID mesh, const Surface *surface) {
  if (surface != nullptr) {
    MeshSurfaceKey key;
    zero(&key);
    key.mesh = mesh.id;
    key.primitive = surface->primitive;
    key.format = surface->format;
    key.vertex_data_size = surface->vertex_data.size();
    key.attribute_data_size = surface->attribute_data.size();
    key.skin_data_size = surface->skin_data.size();
    key.vertex_count = surface->vertex_count;
    key.index_data_size = surface->index_data.size();
    key.index_count = surface->index_count;
    key.aabb = surface->aabb;
    log_entry(&g_mesh_surfaces, pod(key));
  }
  // Gate 5 (G5a, D6): whole-surface copy at the hook, classified (D7), hashed into a GRM1
  // payload, and appended to the hook's own retained-buffer cache (so a later region update can
  // re-hash the whole surface) and to evidence/resources.jsonl.
  if (surface != nullptr && log_active()) {
    MeshSurfaceBuffer buffer;
    rs::MeshSurfaceInput input;
    input.copy = copy_mesh_surface(*surface, &buffer, &input.bytes);
    std::lock_guard<std::mutex> order(g_texture_order);
    const bool omit = omitted("mesh_add_surface");
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!omit && log_active()) {  // LS3: re-checked under the lock
      g_mesh_buffers[mesh.id].push_back(std::move(buffer));
    }
    if (streaming()) {
      mirror().mesh_add_surface(mesh.id, input, current_frame());
    }
    resources().mesh_add_surface(tap_context(), mesh.id, input.copy, omit);
  }
}

void hook_mesh_add_surface(void *self, RID mesh, const SurfaceDataPrefix *surface) {
  OffmainGuard inflight;

  bump(kMeshAddSurface);
  record_mesh_add_surface(mesh, surface);
  original<FnMeshAddSurface>(kMeshAddSurface)(self, mesh, surface);
}

void hook_mesh_add_compact_surface(void *self, RID mesh, const SurfaceData411 *surface) {
  OffmainGuard inflight;

  bump(kMeshAddSurface);
  record_mesh_add_surface(mesh, surface);
  original<decltype(&hook_mesh_add_compact_surface)>(kMeshAddSurface)(self, mesh, surface);
}

PodEntry<RegionKey> region(RID mesh, int surface, int offset, const Vector<uint8_t> *data) {
  RegionKey key;
  zero(&key);
  key.mesh = mesh.id;
  key.surface = surface;
  key.offset = offset;
  key.data_size = data != nullptr ? data->size() : 0;
  const int64_t head = key.data_size < static_cast<int64_t>(kMaxRegionBytes)
                           ? key.data_size
                           : static_cast<int64_t>(kMaxRegionBytes);
  if (head > 0) {
    std::memcpy(key.head, data->ptr(), static_cast<size_t>(head));
  }
  key.head_size = static_cast<uint32_t>(head > 0 ? head : 0);
  return pod(key);
}

// Gate 5 (G5a, D6, D8, Q3a): one of the four mesh_surface_update_*_region hooks. `which` selects
// the retained buffer; the counters.json capture (`region()` above) is unchanged -- it still
// keeps only a 64-byte head for deduplication -- but the hook's own copy for resources.jsonl is
// always the whole `p_data` applied in place, as D6 requires. Bounds are checked exactly as
// GLES3 would (gles3m:536-594): out of range or empty is "rejected" and changes nothing; an
// unknown mesh or surface index is "unknown"; a surface already `unsupported` (D7) only bumps the
// version. The omit-op sabotage leaves the retained bytes stale, as
// for a texture. A converted surface (rs_mesh_payload.h) takes whole vertices, converted; any other
// update refuses it.
using MeshBuffer = rs::SurfaceBufferKind;

const char *mesh_buffer_name(MeshBuffer which) {
  switch (which) {
    case MeshBuffer::kVertex:
      return "vertex";
    case MeshBuffer::kAttribute:
      return "attribute";
    case MeshBuffer::kSkin:
      return "skin";
    case MeshBuffer::kIndex:
      return "index";
  }
  return "";
}

const char *mesh_region_op_name(MeshBuffer which) {
  switch (which) {
    case MeshBuffer::kVertex:
      return "mesh_surface_update_vertex_region";
    case MeshBuffer::kAttribute:
      return "mesh_surface_update_attribute_region";
    case MeshBuffer::kSkin:
      return "mesh_surface_update_skin_region";
    case MeshBuffer::kIndex:
      return "mesh_surface_update_index_region";
  }
  return "";
}

std::vector<uint8_t> *mesh_buffer_field(MeshSurfaceBuffer *buffer, MeshBuffer which) {
  switch (which) {
    case MeshBuffer::kVertex:
      return &buffer->vertex_data;
    case MeshBuffer::kAttribute:
      return &buffer->attribute_data;
    case MeshBuffer::kSkin:
      return &buffer->skin_data;
    case MeshBuffer::kIndex:
      return &buffer->index_data;
  }
  return nullptr;
}

// The size of the engine's buffer of a surface whose kept buffer of that kind has `kept` bytes.
uint64_t engine_buffer_bytes(const MeshSurfaceBuffer &buffer, MeshBuffer which, size_t kept) {
  rs::SurfaceLayout layout;
  if (buffer.source_format == 0 || !rs::surface_layout(buffer.source_format, &layout)) {
    return kept;
  }
  if (which == MeshBuffer::kVertex) {
    return static_cast<uint64_t>(buffer.vertex_count) *
           (layout.position_stride + layout.normal_stride);
  }
  if (which == MeshBuffer::kAttribute) {
    return static_cast<uint64_t>(buffer.vertex_count) * layout.attribute_stride;
  }
  return kept;  // skin and index go in as they are
}

// Drops a surface's bytes and returns the refused surface's description, for the hook log.
rs::MeshSurfaceCopy refuse_mesh_surface(MeshSurfaceBuffer *buffer) {
  buffer->ok = false;
  buffer->source_format = 0;
  buffer->vertex_data = {};
  buffer->attribute_data = {};
  buffer->skin_data = {};
  buffer->index_data = {};
  rs::MeshSurfaceCopy copy;
  copy.reason = "mesh-format";
  copy.primitive = buffer->primitive;
  copy.format = buffer->format;
  copy.vertex_count = buffer->vertex_count;
  copy.index_count = buffer->index_count;
  return copy;
}

void handle_mesh_region_update(MeshBuffer which, RID mesh, int32_t surface, int32_t offset,
                               const Vector<uint8_t> *data) {
  if (!log_active()) {
    return;
  }
  const int64_t bytes = data != nullptr ? data->size() : 0;
  std::lock_guard<std::mutex> order(g_texture_order);
  const bool omit = omitted(mesh_region_op_name(which));
  std::lock_guard<std::mutex> lock(g_mutex);
  const char *outcome = "unknown";
  // The surface the hook log keeps: with its lines on, re-encoded and hashed; without them, only
  // the buffer whose shape it has, so that nothing is built here.
  std::optional<rs::MeshSurfaceCopy> logged;
  const MeshSurfaceBuffer *written = nullptr;
  rs::MeshRegionWrite write;
  const rs::MeshRegionWrite *new_write = nullptr;
  bool refused = false;
  auto it = g_mesh_buffers.find(mesh.id);
  if (it != g_mesh_buffers.end() && surface >= 0 &&
      static_cast<size_t>(surface) < it->second.size()) {
    MeshSurfaceBuffer &buffer = it->second[static_cast<size_t>(surface)];
    if (!buffer.ok) {
      outcome = "applied";  // Q3b: an already-unsupported surface only bumps the version.
    } else {
      std::vector<uint8_t> *field = mesh_buffer_field(&buffer, which);
      // The engine's buffer is the one written: of a converted surface, larger than the one kept.
      const uint64_t engine_bytes = engine_buffer_bytes(buffer, which, field->size());
      const bool in_bounds = data != nullptr && bytes > 0 && offset >= 0 &&
                             static_cast<uint64_t>(offset) + static_cast<uint64_t>(bytes) <=
                                 engine_bytes;
      if (!in_bounds) {
        outcome = "rejected";
      } else {
        outcome = "applied";
        if (!omit) {
          // The bytes of the kept buffer this update changed.
          rs::ConvertedRange range{static_cast<size_t>(offset), static_cast<size_t>(bytes)};
          if (buffer.source_format == 0) {
            std::memcpy(field->data() + range.offset, data->ptr(), range.size);
          } else {
            refused = !rs::convert_region(
                buffer.source_format, buffer.vertex_count, which, static_cast<size_t>(offset),
                data->ptr(), static_cast<size_t>(bytes), &buffer.vertex_data,
                &buffer.attribute_data, &buffer.skin_data, &range);
          }
          if (refused) {
            logged = refuse_mesh_surface(&buffer);
            write.refuse = true;
            new_write = &write;
          } else {
            // the mirror writes the same bytes into its own copy of
            // the payload; only the hook log's line needs the re-encoded surface's hash.
            size_t base = buffer.payload_data_offset;
            if (which != MeshBuffer::kVertex) {
              base += buffer.vertex_data.size();
            }
            if (which == MeshBuffer::kSkin || which == MeshBuffer::kIndex) {
              base += buffer.attribute_data.size();
            }
            if (which == MeshBuffer::kIndex) {
              base += buffer.skin_data.size();
            }
            if (range.size != 0) {
              write.offset = base + range.offset;
              write.data = field->data() + range.offset;
              write.size = range.size;
              new_write = &write;
            }
            if (resources().wants_lines()) {
              rs::PayloadPtr encoded;
              logged = rehash_mesh_surface(buffer, &encoded);
              g_mesh_region_rehashes.fetch_add(1, std::memory_order_relaxed);
            }
            written = &buffer;
          }
        }
      }
    }
  }
  if (streaming()) {
    // G5e: the mirror takes the hook's verdict (D8) and the re-encoded whole surface.
    mirror().mesh_surface_update_region(mesh.id, mesh_region_op_name(which), surface,
                                        std::strcmp(outcome, "applied") == 0, new_write,
                                        current_frame());
  }
  if (!resources().wants_lines() && !refused) {
    if (!omit && std::strcmp(outcome, "applied") == 0) {
      if (written != nullptr) {
        resources().mesh_surface_rewritten(mesh.id, surface, written->primitive, written->format,
                                           written->vertex_count, written->index_count);
      } else {
        resources().mesh_surface_rewritten(mesh.id, -1, 0, 0, 0, 0);
      }
    }
    return;
  }
  resources().mesh_surface_update_region(tap_context(), mesh.id, mesh_buffer_name(which), surface,
                                         offset, bytes, outcome,
                                         logged ? &*logged : nullptr,
                                         omit);
}

void hook_mesh_update_vertex_region(void *self, RID mesh, int surface, int offset,
                                    const Vector<uint8_t> *data) {
  OffmainGuard inflight;

  bump(kMeshUpdateVertexRegion);
  log_entry(&g_vertex_regions, region(mesh, surface, offset, data));
  handle_mesh_region_update(MeshBuffer::kVertex, mesh, surface, offset, data);
  original<FnMeshUpdateRegion>(kMeshUpdateVertexRegion)(self, mesh, surface, offset, data);
}

void hook_mesh_update_attribute_region(void *self, RID mesh, int surface, int offset,
                                       const Vector<uint8_t> *data) {
  OffmainGuard inflight;

  bump(kMeshUpdateAttributeRegion);
  log_entry(&g_attribute_regions, region(mesh, surface, offset, data));
  handle_mesh_region_update(MeshBuffer::kAttribute, mesh, surface, offset, data);
  original<FnMeshUpdateRegion>(kMeshUpdateAttributeRegion)(self, mesh, surface, offset, data);
}

void hook_mesh_clear(void *self, RID mesh) {
  OffmainGuard inflight;

  bump(kMeshClear);
  log_entry(&g_mesh_clears, rids(mesh.id));
  if (log_active()) {
    std::lock_guard<std::mutex> order(g_texture_order);
    const bool omit = omitted("mesh_clear");
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!omit) {
      auto it = g_mesh_buffers.find(mesh.id);
      if (it != g_mesh_buffers.end()) {
        it->second.clear();
      }
    }
    if (streaming()) {
      mirror().mesh_clear(mesh.id, current_frame());
    }
    resources().mesh_clear(tap_context(), mesh.id, omit);
  }
  original<FnRidOnly>(kMeshClear)(self, mesh);
}

void hook_mesh_set_custom_aabb(void *self, RID mesh, const AABB *aabb) {
  OffmainGuard inflight;

  bump(kMeshSetCustomAabb);
  if (aabb != nullptr) {
    MeshAabbKey key;
    zero(&key);
    key.mesh = mesh.id;
    key.aabb = *aabb;
    log_entry(&g_mesh_aabbs, pod(key));
  }
  if (log_active()) {
    std::lock_guard<std::mutex> order(g_texture_order);
    if (streaming() && aabb != nullptr) {
      // G5e: the mesh entry's custom AABB (position xyz, size xyz).
      mirror().mesh_set_custom_aabb(mesh.id,
                                    {aabb->position.x, aabb->position.y, aabb->position.z,
                                     aabb->size.x, aabb->size.y, aabb->size.z},
                                    current_frame());
    }
    resources().mesh_set_custom_aabb(tap_context(), mesh.id, omitted("mesh_set_custom_aabb"));
  }
  original<FnMeshSetCustomAabb>(kMeshSetCustomAabb)(self, mesh, aabb);
}

// --- calibrator 7 hooks --------------------------------

// mesh_create_from_surfaces: RenderingServerDefault allocates and adds every surface directly in
// mesh storage (rsd.h:332-356), so neither mesh_create nor mesh_add_surface is called through the
// vtable -- this is the ONLY place a loaded ArrayMesh's surfaces are seen. Each surface is copied,
// classified and hashed exactly as a plain mesh_add_surface's is.
template <typename Surface>
GRC_HOOK_INLINE void record_mesh_create_from_surfaces(RID result, const Vector<Surface> *surfaces) {
  log_entry(&g_mesh_create_from_surfaces_calls,
           rids(result.id, surfaces != nullptr ? static_cast<uint64_t>(surfaces->size()) : 0));
  if (log_active()) {
    std::vector<MeshSurfaceBuffer> buffers;
    std::vector<rs::MeshSurfaceInput> inputs;
    std::vector<rs::MeshSurfaceCopy> copies;
    const int64_t count = surfaces != nullptr ? surfaces->size() : 0;
    for (int64_t i = 0; i < count; ++i) {
      MeshSurfaceBuffer buffer;
      rs::MeshSurfaceInput input;
      input.copy = copy_mesh_surface(surfaces->ptr()[i], &buffer, &input.bytes);
      copies.push_back(input.copy);
      inputs.push_back(std::move(input));
      buffers.push_back(std::move(buffer));
    }
    // A loader thread may get here: the identity lock orders it against
    // the main thread's mesh taps for the mirror and the log alike.
    std::lock_guard<std::mutex> order(g_texture_order);
    const bool omit = omitted("mesh_create_from_surfaces");
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!omit && log_active()) {  // LS3: re-checked under the lock
      g_mesh_buffers[result.id] = std::move(buffers);
    }
    if (streaming()) {
      mirror().mesh_create_from_surfaces(result.id, inputs, current_frame());
    }
    resources().mesh_create_from_surfaces(tap_context(), result.id, copies, omit);
  }
}

RID hook_mesh_create_from_surfaces(void *self, const Vector<SurfaceDataPrefix> *surfaces,
                                   int32_t blend_shape_count) {
  OffmainGuard inflight;

  bump(kMeshCreateFromSurfaces);
  const RID result =
      original<FnMeshCreateFromSurfaces>(kMeshCreateFromSurfaces)(self, surfaces, blend_shape_count);
  registry_create(result.id, rs::RegistryKind::Mesh);
  record_mesh_create_from_surfaces(result, surfaces);
  return result;
}

RID hook_mesh_create_from_compact_surfaces(void *self, const Vector<SurfaceData411> *surfaces,
                                   int32_t blend_shape_count) {
  OffmainGuard inflight;

  bump(kMeshCreateFromSurfaces);
  const RID result =
      original<decltype(&hook_mesh_create_from_compact_surfaces)>(kMeshCreateFromSurfaces)(self, surfaces, blend_shape_count);
  registry_create(result.id, rs::RegistryKind::Mesh);
  record_mesh_create_from_surfaces(result, surfaces);
  return result;
}

void hook_mesh_update_skin_region(void *self, RID mesh, int surface, int offset,
                                  const Vector<uint8_t> *data) {
  OffmainGuard inflight;

  bump(kMeshUpdateSkinRegion);
  log_entry(&g_skin_regions, region(mesh, surface, offset, data));
  handle_mesh_region_update(MeshBuffer::kSkin, mesh, surface, offset, data);
  original<FnMeshUpdateRegion>(kMeshUpdateSkinRegion)(self, mesh, surface, offset, data);
}

void hook_mesh_update_index_region(void *self, RID mesh, int surface, int offset,
                                   const Vector<uint8_t> *data) {
  OffmainGuard inflight;

  bump(kMeshUpdateIndexRegion);
  log_entry(&g_index_regions, region(mesh, surface, offset, data));
  handle_mesh_region_update(MeshBuffer::kIndex, mesh, surface, offset, data);
  original<FnMeshUpdateRegion>(kMeshUpdateIndexRegion)(self, mesh, surface, offset, data);
}

void hook_mesh_surface_remove(void *self, RID mesh, int surface) {
  OffmainGuard inflight;

  bump(kMeshSurfaceRemove);
  log_entry(&g_mesh_surface_removes, item_value(mesh, surface));
  if (log_active()) {
    std::lock_guard<std::mutex> order(g_texture_order);
    const bool omit = omitted("mesh_surface_remove");
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!omit) {
      auto it = g_mesh_buffers.find(mesh.id);
      if (it != g_mesh_buffers.end() && surface >= 0 &&
          static_cast<size_t>(surface) < it->second.size()) {
        it->second.erase(it->second.begin() + surface);
      }
    }
    if (streaming()) {
      mirror().mesh_surface_remove(mesh.id, surface, current_frame());
    }
    resources().mesh_surface_remove(tap_context(), mesh.id, surface, omit);
  }
  original<FnRidInt>(kMeshSurfaceRemove)(self, mesh, surface);
}
}  // namespace


bool hooks_adopt_mesh(uint64_t rid, const std::vector<rs::AdoptSurface> &surfaces,
                      const float custom_aabb[6]) {
  OffmainGuard inflight;
  if (inflight.standby()) return false;
  if (rid == 0 || !streaming() || !log_active()) {
    return false;
  }
  std::vector<MeshSurfaceBuffer> buffers;
  std::vector<rs::MeshSurfaceInput> inputs;
  std::vector<rs::MeshSurfaceCopy> copies;
  for (const rs::AdoptSurface &a : surfaces) {
    SurfaceView v;
    v.primitive = a.primitive;
    v.format = a.format;
    v.vertex_count = a.vertex_count;
    v.index_count = a.index_count;
    v.aabb = AABB{{a.aabb[0], a.aabb[1], a.aabb[2]}, {a.aabb[3], a.aabb[4], a.aabb[5]}};
    v.uv_scale = Vector4{a.uv_scale[0], a.uv_scale[1], a.uv_scale[2], a.uv_scale[3]};
    v.vertex = a.vertex;
    v.vertex_bytes = a.vertex_bytes;
    v.attribute = a.attribute;
    v.attribute_bytes = a.attribute_bytes;
    v.skin = a.skin;
    v.skin_bytes = a.skin_bytes;
    v.index = a.index;
    v.index_bytes = a.index_bytes;
    v.blend_shape_bytes = a.blend_shape_bytes;
    MeshSurfaceBuffer buffer;
    rs::MeshSurfaceInput input;
    input.copy = copy_mesh_surface(v, &buffer, &input.bytes);
    copies.push_back(input.copy);
    inputs.push_back(std::move(input));
    buffers.push_back(std::move(buffer));
  }
  std::array<float, 6> aabb = {custom_aabb[0], custom_aabb[1], custom_aabb[2],
                               custom_aabb[3], custom_aabb[4], custom_aabb[5]};
  std::lock_guard<std::mutex> order(g_texture_order);
  if (mirror().knows_mesh(rid)) {
    return false;
  }
  std::lock_guard<std::mutex> lock(g_mutex);
  g_mesh_buffers[rid] = std::move(buffers);
  mirror().mesh_adopt(rid, inputs, aabb, current_frame());
  resources().mesh_adopt(tap_context(), rid, copies);
  return true;
}

namespace hooks_impl {

template <> void *thunk_ptr<kSkeletonCreate>() { return as_ptr(&AttachmentThunk<kSkeletonCreate, &hook_skeleton_create>::call); }
template <> void *thunk_ptr<kSkeletonAllocate>() { return as_ptr(&AttachmentThunk<kSkeletonAllocate, &hook_skeleton_allocate_data>::call); }
template <> void *thunk_ptr<kSkeletonBone>() { return as_ptr(&AttachmentThunk<kSkeletonBone, &hook_skeleton_bone_set_transform_2d>::call); }
template <> void *thunk_ptr<kSkeletonBase>() { return as_ptr(&AttachmentThunk<kSkeletonBase, &hook_skeleton_set_base_transform_2d>::call); }
template <> void *thunk_ptr<kSkeletonBatch>() { return as_ptr(&AttachmentThunk<kSkeletonBatch, &hook_skeleton_set_bone_transforms_2d>::call); }
template <> void *thunk_ptr<kMeshCreate>() { return as_ptr(&AttachmentThunk<kMeshCreate, &hook_mesh_create>::call); }
void *mesh_add_compact_surface_thunk() {
  return as_ptr(&AttachmentThunk<kMeshAddSurface, &hook_mesh_add_compact_surface>::call);
}
template <> void *thunk_ptr<kMeshAddSurface>() { return as_ptr(&AttachmentThunk<kMeshAddSurface, &hook_mesh_add_surface>::call); }
template <> void *thunk_ptr<kMeshUpdateVertexRegion>() { return as_ptr(&AttachmentThunk<kMeshUpdateVertexRegion, &hook_mesh_update_vertex_region>::call); }
template <> void *thunk_ptr<kMeshUpdateAttributeRegion>() { return as_ptr(&AttachmentThunk<kMeshUpdateAttributeRegion, &hook_mesh_update_attribute_region>::call); }
template <> void *thunk_ptr<kMeshClear>() { return as_ptr(&AttachmentThunk<kMeshClear, &hook_mesh_clear>::call); }
template <> void *thunk_ptr<kMeshSetCustomAabb>() { return as_ptr(&AttachmentThunk<kMeshSetCustomAabb, &hook_mesh_set_custom_aabb>::call); }
void *mesh_create_from_compact_surfaces_thunk() {
  return as_ptr(&AttachmentThunk<kMeshCreateFromSurfaces, &hook_mesh_create_from_compact_surfaces>::call);
}
template <> void *thunk_ptr<kMeshCreateFromSurfaces>() { return as_ptr(&AttachmentThunk<kMeshCreateFromSurfaces, &hook_mesh_create_from_surfaces>::call); }
template <> void *thunk_ptr<kMeshUpdateSkinRegion>() { return as_ptr(&AttachmentThunk<kMeshUpdateSkinRegion, &hook_mesh_update_skin_region>::call); }
template <> void *thunk_ptr<kMeshUpdateIndexRegion>() { return as_ptr(&AttachmentThunk<kMeshUpdateIndexRegion, &hook_mesh_update_index_region>::call); }
template <> void *thunk_ptr<kMeshSurfaceRemove>() { return as_ptr(&AttachmentThunk<kMeshSurfaceRemove, &hook_mesh_surface_remove>::call); }
}  // namespace hooks_impl

}  // namespace grc

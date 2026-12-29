#include "rs_mirror.h"
#include "rs_skeleton_points.h"

#include "rs_command_digest.h"
#include "rs_flipbooks.h"
#include "rs_texture_delivery.h"
#include "rs_texture_release.h"
#include "rs_texture_worker.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <iterator>
#include <map>
#include <set>
#include <cstring>
#include <memory>
#include <utility>

#include "rs2_codec.h"
#include "rs2_diff.h"
#include "rs_sha256.h"
#include "rs_shader_payload.h"
#include "rs_records.h"
#include "rs_texture_payload.h"
#include "rs_mirror_internal.h"

namespace grc {
namespace rs {

using namespace rs2;  // NOLINT: the wire types are the mirror's own types

// --- meshes ------------------------------------------------

namespace {

MeshReason mesh_reason_from_text(const std::string &text) {
  if (text == "mesh-blend-shapes") {
    return MeshReason::MeshBlendShapes;
  }
  if (text == "payload-too-large") {
    return MeshReason::PayloadTooLarge;
  }
  return MeshReason::MeshFormat;
}

std::int32_t clamp_count(std::int64_t value) {
  return static_cast<std::int32_t>(std::max<std::int64_t>(value, 0));
}

// The offset of a GRM1 payload's first vertex float (magic, meta length, meta, the 40-byte
// geometry block), or 0 when the payload has no whole first vertex x (render-stream.md "Mesh payload").
std::size_t first_vertex_offset(const PayloadBytes &payload) {
  if (payload.size() < 12) {
    return 0;
  }
  const std::uint32_t meta_len = static_cast<std::uint32_t>(payload[8]) |
                                 (static_cast<std::uint32_t>(payload[9]) << 8) |
                                 (static_cast<std::uint32_t>(payload[10]) << 16) |
                                 (static_cast<std::uint32_t>(payload[11]) << 24);
  const std::size_t offset = 12 + static_cast<std::size_t>(meta_len) + 40;
  return offset + 4 <= payload.size() ? offset : 0;
}

}  // namespace

const Mirror::Mesh *Mirror::peek_mesh(std::uint64_t rid) const {
  const auto it = mesh_by_rid_.find(rid);
  return it == mesh_by_rid_.end() ? nullptr : it->second.mesh;  // HC6: the entry directly
}

Mirror::Mesh *Mirror::find_mesh(std::uint64_t rid) {
  const auto it = mesh_by_rid_.find(rid);
  if (it == mesh_by_rid_.end()) {
    return nullptr;
  }
  meshes_.mark(it->second.id, it->second.mesh);  // HC4b: marks; HC6: the entry directly
  return it->second.mesh;
}

Mirror::Mesh *Mirror::mesh_for(std::uint64_t rid, const char *op, std::uint64_t frame) {
  if (omit_op_matches(op, frame)) {
    ++stats_.dropped_omit_op;
    return nullptr;
  }
  Mesh *mesh = find_mesh(rid);
  if (mesh == nullptr) {
    ++stats_.mesh_unknown;
    return nullptr;
  }
  return mesh;
}

Mirror::MeshSurf Mirror::mesh_surface(const MeshSurfaceInput &input, std::uint64_t frame) {
  MeshSurf out;
  out.primitive = input.copy.primitive;
  out.format = static_cast<std::int64_t>(input.copy.format);
  out.vertex_count = clamp_count(input.copy.vertex_count);
  out.index_count = clamp_count(input.copy.index_count);
  out.ok = input.copy.status == "ok" && input.bytes != nullptr && out.primitive >= 0 &&
           out.primitive < 5;
  if (!out.ok) {
    out.reason = mesh_reason_from_text(input.copy.reason);
    return out;
  }
  // HC3: the hook's payload, shared with nothing else the mirror keeps (a region write copies it
  // first, `writable` being null until then), and the hook's own hash of it.
  out.bytes = input.bytes;
  out.key = next_surface_key_++;
  out.hash = input.copy.hash;
  if (perturb_vertex_frame_ != 0 && frame >= perturb_vertex_frame_ && out.vertex_count > 0 &&
      first_vertex_offset(*input.bytes) != 0) {
    // Q3c (G5e): the recorded payload's first vertex x + 1.0, as a new copy re-hashed; the
    // engine, the hook's retained buffers and the hook log keep the true bytes. HC3: `bytes`
    // stays true; the copy is built when a snapshot publishes it, its hash when read.
    out.perturb = true;
    out.hash.clear();
  }
  return out;
}

namespace {

// perturb-vertex (Q3c): `payload` with its first vertex x + 1.0, as a new copy.
PayloadPtr perturbed_copy(const PayloadBytes &payload) {
  const std::size_t offset = first_vertex_offset(payload);
  auto copy = std::make_shared<PayloadBytes>(payload);
  if (offset != 0) {
    float x = 0.0f;
    std::memcpy(&x, copy->data() + offset, sizeof(x));
    x += 1.0f;
    std::memcpy(copy->data() + offset, &x, sizeof(x));
  }
  return copy;
}

// perturb-vertex: whether x + 1.0 moves a bit of `payload`'s first vertex x (not for |x| >= 2^24,
// an infinity or a NaN that stays one).
bool perturb_moves(const PayloadBytes &payload) {
  const std::size_t offset = first_vertex_offset(payload);
  if (offset == 0) {
    return false;
  }
  float x = 0.0f;
  std::memcpy(&x, payload.data() + offset, sizeof(x));
  const float y = x + 1.0f;
  return std::memcmp(&x, &y, sizeof(x)) != 0;
}

}  // namespace

void Mirror::publish_skeletons(Snapshot &out) {
  using skeleton::Transform;
  struct Published {
    const Skeleton *source = nullptr;
    skeleton::Bounds bounds;
  };
  std::map<std::uint32_t, Published> used;
  for (const auto &item : out.items) {
    if (!item.skeleton) continue;
    auto &entry = used[item.skeleton];
    entry.source = &skeletons_.find(items_.find(item.id)->skeleton_rid)->second;
    if (!skeleton_grids_.position) continue;

    const Transform identity(kIdentityXform.data());
    const Transform base(entry.source->pose.data());
    Transform x(item.xform.data()), canvas = identity;
    auto parent = item.parent;
    std::size_t depth = 0;
    while (parent.kind == ParentKind::Item) {
      const auto *p = out.items.find(parent.id);
      if (!p || ++depth > out.items.size()) {
        entry.bounds.box.known = false;
        break;
      }
      x = Transform(p->xform.data()) * x;
      parent = p->parent;
    }
    if (item.use_identity_transform) x = identity;
    if (parent.kind == ParentKind::Canvas) {
      if (const auto *c = out.canvases.find(parent.id)) canvas = Transform(c->xform.data());
    }
    if (!x.det() || !base.det()) entry.bounds.box.known = false;
    Transform draw = identity;
    for (const auto &cmd : item.commands) {
      if (cmd.kind == CommandKind::AddSetTransform) draw = Transform(cmd.transform.data());
      if (cmd.kind != CommandKind::AddMesh) continue;
      const auto mesh = meshes_.all().find(cmd.mesh);
      if (mesh == meshes_.all().end() || mesh->second.status != MeshStatus::Ok) {
        entry.bounds.box.known = false;
        continue;
      }
      for (const auto &surface : mesh->second.surfaces) {
        if (!(surface.format & kArrayFormatBones)) continue;
        if (!surface.skin_box) {
          surface.skin_box = std::make_shared<skeleton::Box>(skin_bounds(surface));
        }
        const auto command = draw * Transform(cmd.transform.data());
        entry.bounds.include(*surface.skin_box, base, x, canvas, command);
        // A shared canvas also draws under each viewport's own global and row transforms.
        if (viewports_live_ && parent.kind == ParentKind::Canvas) {
          for (const auto &[id, viewport] : viewports_) {
            for (const auto &row : viewport.entry.canvases) {
              if (row.canvas != parent.id) continue;
              const auto c = Transform(viewport.entry.global_xform.data()) * Transform(row.xform.data());
              entry.bounds.include(*surface.skin_box, base, x, c, command);
            }
          }
        }
      }
    }
  }
  for (const auto &[id, entry] : used) {
    auto &published = out.skeletons.emplace_back(SkeletonEntry{id, {}});
    entry.bounds.round_pose(skeleton_grids_, entry.source->pose, &published.floats);
  }
}

skeleton::Box Mirror::skin_bounds(const MeshSurf &surface) {
  const auto &bytes = surface.perturb ? surface.perturbed : surface.bytes;
  const auto offset = bytes ? first_vertex_offset(*bytes) : 0;
  if (!offset) {
    skeleton::Box unknown;
    unknown.known = false;
    return unknown;
  }
  const auto body = offset - 40;  // geometry block before the first vertex
  return skeleton::points(bytes->data() + body, bytes->size() - body,
                          surface.format, surface.vertex_count);
}

bool Mirror::apply_region(MeshSurf *surface, const MeshRegionWrite &write, std::uint64_t frame) {
  if (!surface->ok || surface->bytes == nullptr || write.data == nullptr || write.size == 0 ||
      write.offset > surface->bytes->size() || write.size > surface->bytes->size() - write.offset) {
    return false;  // never happens: the hook checked the bounds against its own copy (D8)
  }
  const bool differs =
      std::memcmp(surface->bytes->data() + write.offset, write.data, write.size) != 0;
  // perturb-vertex starts applying to a surface at its first update at or after its frame (as the
  // re-encoded surface the hook handed over before HC3 did).
  const bool starts = perturb_vertex_frame_ != 0 && frame >= perturb_vertex_frame_ &&
                      surface->vertex_count > 0 && !surface->perturb &&
                      first_vertex_offset(*surface->bytes) != 0;
  if (differs) {
    // `bytes` and `writable` are the mirror's own two references. Any other is a snapshot's.
    if (surface->writable == nullptr || !only_holder(surface->writable, 2)) {
      // Held by a snapshot (or still the hook's): copy before writing.
      surface->writable = std::make_shared<PayloadBytes>(*surface->bytes);
      surface->bytes = surface->writable;
      ++stats_.mesh_payload_copies;
    }
    std::memcpy(surface->writable->data() + write.offset, write.data, write.size);
  }
  if (starts) {
    surface->perturb = true;
  }
  // W11b: a content change only when the published bytes differ (before HC3: when the re-encoded
  // payload's SHA-256 did); an update writing the bytes already there changes nothing.
  const bool changed = differs || (starts && perturb_moves(*surface->bytes));
  if (changed || starts) {
    surface->hash.clear();
    surface->perturbed.reset();
    surface->body.reset();
    surface->skin_box.reset();
  }
  if (changed) {
    surface->key = next_surface_key_++;
  }
  return changed;
}

PayloadPtr Mirror::publish_surface(MeshSurf *surface) {
  if (surface->bytes == nullptr) {
    return nullptr;
  }
  if (!surface->perturb) {
    return surface->bytes;
  }
  if (surface->perturbed == nullptr) {
    surface->perturbed = perturbed_copy(*surface->bytes);
  }
  return surface->perturbed;
}

const std::string &Mirror::surface_hash(MeshSurf *surface, bool dynamic) {
  if (surface->hash.empty() && surface->bytes != nullptr) {
    const PayloadPtr published = publish_surface(surface);
    surface->hash = sha256_hex(published->data(), published->size());
    ++stats_.mesh_surface_hashes;
    if (dynamic) {
      ++stats_.dynamic_surface_hashes;
    }
  }
  return surface->hash;
}

void Mirror::recompute_mesh_status(Mesh *mesh) {
  if (mesh->status == MeshStatus::Freed) {
    return;
  }
  for (const MeshSurf &surface : mesh->surfaces) {
    if (!surface.ok) {
      mesh->status = MeshStatus::Unsupported;
      mesh->has_reason = true;
      mesh->reason = surface.reason;
      return;
    }
  }
  mesh->status = MeshStatus::Ok;
  mesh->has_reason = false;
}

bool Mirror::mesh_referenced(std::uint32_t id) const {
  shadow_references();
  return refs_.meshes.any(id);
}

void Mirror::retire_mesh(std::uint32_t id) {
  Mesh *found = meshes_.mut(id);
  if (found == nullptr) {
    return;
  }
  Mesh &mesh = *found;
  if (mesh.rid != 0) {
    mesh_by_rid_.erase(mesh.rid);
    mesh.rid = 0;
  }
  if (!mesh_referenced(id)) {
    meshes_.erase(id);
    return;
  }
  // render-stream.md "Meshes": a tombstone keeps its id and version, drops its surfaces;
  // a command naming it draws nothing.
  mesh.status = MeshStatus::Freed;
  mesh.has_reason = false;
  mesh.surfaces.clear();
}

namespace {

// W11b (render-stream.md "Meshes"): a GRM1 payload without its 8-byte magic, its u32le
// meta length and its meta -- the 40 geometry bytes, then the vertex, attribute, skin and index
// bytes. Empty when `payload` is too short to hold its own header (never for a hook's payload).
std::shared_ptr<const std::vector<std::uint8_t>> mesh_body(const PayloadBytes &payload) {
  if (payload.size() < 12) {
    return std::make_shared<const std::vector<std::uint8_t>>();
  }
  const std::uint32_t meta = static_cast<std::uint32_t>(payload[8]) |
                             (static_cast<std::uint32_t>(payload[9]) << 8) |
                             (static_cast<std::uint32_t>(payload[10]) << 16) |
                             (static_cast<std::uint32_t>(payload[11]) << 24);
  const std::size_t start = 12 + static_cast<std::size_t>(meta);
  if (start > payload.size()) {
    return std::make_shared<const std::vector<std::uint8_t>>();
  }
  return std::make_shared<const std::vector<std::uint8_t>>(
      payload.begin() + static_cast<std::ptrdiff_t>(start), payload.end());
}

}  // namespace

void Mirror::mesh_changed(Mesh *mesh, std::uint64_t frame) {
  ++stats_.mesh_content_changes;
  // stale-dynamic: the first dynamic mesh that changes at or after the frame keeps its serial.
  const bool stale = v11_.stale_dynamic_frame != 0 && frame >= v11_.stale_dynamic_frame &&
                     mesh->dynamic &&
                     (stale_dynamic_mesh_ == 0 || stale_dynamic_mesh_ == mesh->id);
  if (stale) {
    stale_dynamic_mesh_ = mesh->id;
  } else {
    ++mesh->content_serial;
  }
  // Classification counts change frames: never the frame the mesh was built in, once per frame.
  if (frame == mesh->born_frame || frame == mesh->change_frame) {
    return;
  }
  if (mesh->change_frame != 0 &&
      frame - mesh->change_frame <= static_cast<std::uint64_t>(v11_.mesh_dynamic.frames)) {
    mesh->promote = true;
  }
  mesh->change_frame = frame;
}

void Mirror::classify_mesh(Mesh *mesh) {
  const bool wanted = !mesh->dynamic &&
                      (v11_.mesh_dynamic.mode == MeshDynamicMode::All ||
                       (v11_.mesh_dynamic.mode == MeshDynamicMode::Auto && mesh->promote));
  mesh->promote = false;
  if (!wanted || mesh->status != MeshStatus::Ok || mesh->surfaces.empty()) {
    return;
  }
  std::uint64_t total = 0;
  for (MeshSurf &surface : mesh->surfaces) {
    if (!surface.ok || surface.bytes == nullptr) {
      return;
    }
    if (surface.body == nullptr) {
      surface.body = mesh_body(*publish_surface(&surface));
    }
    total += surface.body->size();
  }
  if (total == 0 || total > v11_.mesh_dynamic.max_bytes) {
    return;  // max_bytes 0: no mesh qualifies, as `off`
  }
  mesh->dynamic = true;
  ++stats_.mesh_promotions;
}

MeshEntry Mirror::wire_mesh(Mesh *mesh_ptr,
                            std::vector<std::pair<std::string, PayloadPtr>> *payloads) {
  Mesh &mesh = *mesh_ptr;
  MeshEntry out;
  out.id = mesh.id;
  out.status = mesh.status;
  out.version = mesh.version;
  out.origin = mesh.origin;  // G8r
  out.adopted_content = mesh.adopted_content;
  out.has_reason = mesh.status == MeshStatus::Unsupported && mesh.has_reason;
  out.reason = mesh.reason;
  out.has_aabb = mesh.status != MeshStatus::Freed;
  if (out.has_aabb) {
    out.custom_aabb = mesh.custom_aabb;
  }
  if (mesh.status == MeshStatus::Ok) {
    // W11b: a dynamic entry's surfaces also carry their bodies.
    const bool dynamic = mesh.dynamic && !mesh.surfaces.empty();
    // a static surface's hash names its payload on the wire, so it
    // is always computed (once per content); a dynamic one's only when something reads it.
    const bool hashed = !dynamic || dynamic_hashes_read();
    out.surfaces.reserve(mesh.surfaces.size());
    for (MeshSurf &surface : mesh.surfaces) {
      MeshSurface wire;
      PayloadPtr published;
      if (surface.bytes != nullptr) {
        published = publish_surface(&surface);
        if (hashed) {
          wire.hash = surface_hash(&surface, dynamic);
        } else {
          wire.hash = "hc3-key:" + std::to_string(surface.key);
          wire.hash_is_key = true;
        }
      } else {
        wire.hash = surface.hash;
      }
      wire.payload_bytes = published != nullptr ? published->size() : 0;
      wire.primitive = static_cast<Primitive>(surface.primitive);
      wire.format = surface.format;
      wire.vertex_count = surface.vertex_count;
      wire.index_count = surface.index_count;
      if (dynamic && published != nullptr) {
        if (surface.body == nullptr) {
          surface.body = mesh_body(*published);
        }
        wire.body = surface.body;
      }
      if (payloads != nullptr && published != nullptr && !wire.hash_is_key) {
        payloads->emplace_back(wire.hash, std::move(published));
      }
      out.surfaces.push_back(std::move(wire));
    }
    if (dynamic) {
      out.dynamic = true;
      out.content_serial = mesh.content_serial;
    }
  }
  return out;
}

MeshEntry Mirror::wire_mesh_peek(const Mesh &mesh,
                                 std::vector<std::pair<std::string, PayloadPtr>> *payloads) const {
  // wire_mesh() as the full walk ran it, computing what wire_mesh() caches (the perturbed copy,
  // the hash, the /11 body) locally when the cache is empty, so the oracle moves no counter.
  MeshEntry out;
  out.id = mesh.id;
  out.status = mesh.status;
  out.version = mesh.version;
  out.origin = mesh.origin;
  out.adopted_content = mesh.adopted_content;
  out.has_reason = mesh.status == MeshStatus::Unsupported && mesh.has_reason;
  out.reason = mesh.reason;
  out.has_aabb = mesh.status != MeshStatus::Freed;
  if (out.has_aabb) {
    out.custom_aabb = mesh.custom_aabb;
  }
  if (mesh.status == MeshStatus::Ok) {
    const bool dynamic = mesh.dynamic && !mesh.surfaces.empty();
    const bool hashed = !dynamic || dynamic_hashes_read();
    for (const MeshSurf &surface : mesh.surfaces) {
      MeshSurface wire;
      PayloadPtr published;
      if (surface.bytes != nullptr) {
        published = !surface.perturb            ? surface.bytes
                    : surface.perturbed != nullptr ? surface.perturbed
                                                   : perturbed_copy(*surface.bytes);
        if (hashed) {
          wire.hash = !surface.hash.empty() ? surface.hash
                                            : sha256_hex(published->data(), published->size());
        } else {
          wire.hash = "hc3-key:" + std::to_string(surface.key);
          wire.hash_is_key = true;
        }
      } else {
        wire.hash = surface.hash;
      }
      wire.payload_bytes = published != nullptr ? published->size() : 0;
      wire.primitive = static_cast<Primitive>(surface.primitive);
      wire.format = surface.format;
      wire.vertex_count = surface.vertex_count;
      wire.index_count = surface.index_count;
      if (dynamic && published != nullptr) {
        wire.body = surface.body != nullptr ? surface.body : mesh_body(*published);
      }
      if (payloads != nullptr && published != nullptr && !wire.hash_is_key) {
        payloads->emplace_back(wire.hash, std::move(published));
      }
      out.surfaces.push_back(std::move(wire));
    }
    if (dynamic) {
      out.dynamic = true;
      out.content_serial = mesh.content_serial;
    }
  }
  return out;
}

void Mirror::mesh_create(std::uint64_t rid, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (rid == 0 || dropped_identity("mesh_create", frame)) {
    return;
  }
  const auto stale = mesh_by_rid_.find(rid);
  if (stale != mesh_by_rid_.end()) {
    retire_mesh(stale->second.id);  // a recycled RID value: the old id is gone
  }
  Mesh mesh;
  mesh.id = next_mesh_id_++;
  mesh.rid = rid;
  mesh.born_frame = frame;
  const std::uint32_t id = mesh.id;
  Mesh &placed = meshes_.emplace(id, std::move(mesh));
  mesh_by_rid_[rid] = {id, &placed};  // HC6: the entry's node, stable until erased
}

void Mirror::mesh_create_from_surfaces(std::uint64_t rid,
                                       const std::vector<MeshSurfaceInput> &surfaces,
                                       std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (rid == 0 || dropped_identity("mesh_create_from_surfaces", frame)) {
    return;
  }
  const auto stale = mesh_by_rid_.find(rid);
  if (stale != mesh_by_rid_.end()) {
    retire_mesh(stale->second.id);
  }
  Mesh mesh;
  mesh.id = next_mesh_id_++;
  mesh.rid = rid;
  mesh.born_frame = frame;
  for (const MeshSurfaceInput &input : surfaces) {
    mesh.surfaces.push_back(mesh_surface(input, frame));
  }
  recompute_mesh_status(&mesh);
  const std::uint32_t id = mesh.id;
  Mesh &placed = meshes_.emplace(id, std::move(mesh));
  mesh_by_rid_[rid] = {id, &placed};  // HC6: the entry's node, stable until erased
}

void Mirror::mesh_adopt(std::uint64_t rid, const std::vector<MeshSurfaceInput> &surfaces,
                        const std::array<float, 6> &custom_aabb, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (rid == 0 || mesh_by_rid_.count(rid) != 0) {
    return;
  }
  ++epoch_;
  Mesh mesh;
  mesh.id = next_mesh_id_++;
  mesh.rid = rid;
  mesh.origin = Origin::Adopted;
  mesh.adopted_content = AdoptedContent::Creation;
  mesh.custom_aabb = custom_aabb;
  mesh.born_frame = frame;
  for (const MeshSurfaceInput &input : surfaces) {
    mesh.surfaces.push_back(mesh_surface(input, frame));
  }
  recompute_mesh_status(&mesh);
  const std::uint32_t id = mesh.id;
  Mesh &placed = meshes_.emplace(id, std::move(mesh));
  mesh_by_rid_[rid] = {id, &placed};  // HC6: the entry's node, stable until erased
}

void Mirror::mesh_add_surface(std::uint64_t rid, const MeshSurfaceInput &surface,
                              std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  Mesh *mesh = mesh_for(rid, "mesh_add_surface", frame);
  if (mesh == nullptr) {
    return;
  }
  ++epoch_;
  mesh->surfaces.push_back(mesh_surface(surface, frame));
  mesh->version += 1;
  mesh_changed(mesh, frame);
  recompute_mesh_status(mesh);
}

void Mirror::mesh_surface_update_region(std::uint64_t rid, const char *op, std::int32_t surface,
                                        bool applied, const MeshRegionWrite *write,
                                        std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  Mesh *mesh = mesh_for(rid, op, frame);
  if (mesh == nullptr || !applied) {
    return;  // D8: a rejected (out of bounds, empty) update changes nothing, as in GLES3
  }
  ++epoch_;
  mesh->version += 1;
  if (write != nullptr && surface >= 0 &&
      static_cast<std::size_t>(surface) < mesh->surfaces.size()) {
    // HC3: the region lands in the mirror's copy of the payload; no re-encode, no hash here.
    MeshSurf &target = mesh->surfaces[static_cast<std::size_t>(surface)];
    if (write->refuse) {
      MeshSurf refused;
      refused.primitive = target.primitive;
      refused.format = target.format;
      refused.vertex_count = target.vertex_count;
      refused.index_count = target.index_count;
      refused.reason = rs2::MeshReason::MeshFormat;
      target = std::move(refused);
      mesh_changed(mesh, frame);
    } else if (apply_region(&target, *write, frame)) {
      mesh_changed(mesh, frame);
    }
  }
  recompute_mesh_status(mesh);
}

void Mirror::mesh_surface_remove(std::uint64_t rid, std::int32_t surface, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  Mesh *mesh = mesh_for(rid, "mesh_surface_remove", frame);
  if (mesh == nullptr || surface < 0 ||
      static_cast<std::size_t>(surface) >= mesh->surfaces.size()) {
    return;
  }
  ++epoch_;
  mesh->surfaces.erase(mesh->surfaces.begin() + surface);
  mesh->version += 1;
  mesh_changed(mesh, frame);
  recompute_mesh_status(mesh);
}

void Mirror::mesh_clear(std::uint64_t rid, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  Mesh *mesh = mesh_for(rid, "mesh_clear", frame);
  if (mesh == nullptr) {
    return;
  }
  ++epoch_;
  if (!mesh->surfaces.empty()) {
    mesh_changed(mesh, frame);
  }
  mesh->surfaces.clear();
  mesh->version += 1;
  if (mesh->origin == Origin::Adopted) {
    mesh->adopted_content = AdoptedContent::Current;  // G8r: nothing of the creation copy is left
  }
  recompute_mesh_status(mesh);
}

void Mirror::mesh_set_custom_aabb(std::uint64_t rid, const std::array<float, 6> &aabb,
                                  std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  Mesh *mesh = mesh_for(rid, "mesh_set_custom_aabb", frame);
  if (mesh == nullptr) {
    return;
  }
  ++epoch_;
  mesh->custom_aabb = aabb;
  mesh->version += 1;
}

bool Mirror::add_mesh(std::uint64_t rid, std::uint64_t mesh_rid, const Xform &transform,
                      const Color4 &modulate, std::uint64_t texture, std::uint64_t frame,
                      bool known_only) {
  std::lock_guard<std::mutex> lock(mutex_);
  static const char kOp[] = "canvas_item_add_mesh";
  const Mesh *mesh = peek_mesh(mesh_rid);  // HC4b: a read, no mark
  if (known_only && ((mesh == nullptr && mesh_rid != 0) ||
                     (texture != 0 && texture_by_rid_.count(texture) == 0))) {
    return false;
  }
  Item *item = geometry_item(rid, kOp, frame);
  if (item == nullptr) {
    return true;
  }
  std::uint32_t tex = 0;
  if (mesh != nullptr && item->state.commands.size() < max_commands_ && texture != 0) {
    const auto known = texture_by_rid_.find(texture);
    if (known != texture_by_rid_.end()) {
      tex = known->second;
    }
  }
  if (tex != 0) {
    // Built in place: a known mesh and texture leave nothing to refuse.
    note_proxy_use(tex, item->rid);
    Command &command = *emplace_command(item, frame);
    command.kind = CommandKind::AddMesh;
    command.mesh = mesh->id;
    command.has_tex = true;
    command.tex = tex;
    command.transform = transform;
    command.modulate = modulate;
    count_refs(command, true);
    return true;
  }
  Command command;
  if (mesh == nullptr) {
    // render-stream.md "Draw commands": a mesh the capture never saw created (or RID()).
    command.kind = CommandKind::Unsupported;
    command.name = kOp;
    command.unsupported_reason = UnsupportedCmdReason::UnknownMesh;
  } else {
    command.kind = CommandKind::AddMesh;
    command.mesh = mesh->id;
    command.transform = transform;
    command.modulate = modulate;
    geometry_texture(texture, kOp, *item, &command);
  }
  push_command(item, std::move(command), frame);
  return true;
}

// --- multimeshes (PM1) -----------------------

namespace {

bool float_bits_equal(const float *a, const float *b, std::size_t n) {
  return n == 0 || std::memcmp(a, b, n * sizeof(float)) == 0;
}

}  // namespace

Mirror::Multimesh *Mirror::find_multimesh(std::uint64_t rid) {
  if (rid == 0) {
    return nullptr;
  }
  const auto it = multimesh_by_rid_.find(rid);
  return it == multimesh_by_rid_.end() ? nullptr : &multimeshes_.at(it->second);
}

bool Mirror::knows_multimesh(std::uint64_t rid) const {
  std::lock_guard<std::mutex> lock(mutex_);
  return rid != 0 && multimesh_by_rid_.count(rid) != 0;
}

Mirror::Multimesh *Mirror::multimesh_for(std::uint64_t rid, const char *op, std::uint64_t frame,
                                         MultimeshCall *out) {
  if (!mm_options_.enabled) {
    return nullptr;
  }
  Multimesh *mm = find_multimesh(rid);
  if (mm == nullptr) {
    ++stats_.multimesh_unknown;
    return nullptr;
  }
  out->known = true;
  out->id = mm->id;
  out->version = mm->version;
  if (omit_op_matches(op, frame)) {
    ++stats_.dropped_omit_op;
    out->omitted = true;
    out->accepted = true;  // the engine still takes it; the mirror does not
    return nullptr;
  }
  return mm;
}

std::uint32_t Mirror::multimesh_stride(const Multimesh &mm) {
  return (mm.format == 1 ? 12u : 8u) + (mm.colors ? 4u : 0u) + (mm.custom ? 4u : 0u);
}

bool Mirror::multimesh_referenced(std::uint32_t id) const {
  shadow_references();
  return refs_.multimeshes.any(id);
}

void Mirror::multimesh_buffer_moved(Multimesh *mm, std::uint64_t frame) {
  // stale-buffer (rule 11): the first multimesh whose buffer changes at or after the frame keeps
  // its serial from then on.
  if (mm_options_.stale_buffer_frame != 0 && frame >= mm_options_.stale_buffer_frame &&
      (stale_buffer_multimesh_ == 0 || stale_buffer_multimesh_ == mm->id)) {
    stale_buffer_multimesh_ = mm->id;
    return;
  }
  ++mm->buffer_serial;
}

std::vector<float> *Mirror::multimesh_writable(Multimesh *mm) {
  if (mm->buffer == nullptr) {
    return nullptr;
  }
  if (mm->buffer.use_count() > 1) {
    mm->buffer = std::make_shared<std::vector<float>>(*mm->buffer);  // a snapshot still holds it
  } else {
    // HC5: a snapshot's last holder may have let go on the encode thread (acq_rel); this orders
    // its reads before our writes.
    std::atomic_thread_fence(std::memory_order_acquire);
  }
  return mm->buffer.get();
}

bool Mirror::multimesh_patch(Multimesh *mm, std::int32_t index, std::uint32_t offset,
                             const float *values, std::uint32_t count, std::uint64_t frame) {
  if (mm->buffer == nullptr) {
    return true;  // payload-too-large keeps no shadow: every accepted call moves the version
  }
  const std::size_t at = static_cast<std::size_t>(index) * multimesh_stride(*mm) + offset;
  if (at + count > mm->buffer->size()) {
    return false;  // never: the index and the layout were checked
  }
  if (float_bits_equal(mm->buffer->data() + at, values, count)) {
    return false;
  }
  std::vector<float> *buffer = multimesh_writable(mm);
  std::memcpy(buffer->data() + at, values, count * sizeof(float));
  multimesh_buffer_moved(mm, frame);
  return true;
}

Mirror::MultimeshCall Mirror::multimesh_create(std::uint64_t rid, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  MultimeshCall out;
  if (!mm_options_.enabled || rid == 0) {
    return out;
  }
  if (omit_op_matches("multimesh_create", frame)) {
    ++stats_.dropped_omit_op;
    out.omitted = true;
    out.accepted = true;
    return out;
  }
  const auto stale = multimesh_by_rid_.find(rid);
  if (stale != multimesh_by_rid_.end()) {
    // A recycled RID value: the old id leaves (a tombstone while named).
    MultimeshCall ignored;
    Multimesh &old = multimeshes_.at(stale->second);
    multimesh_by_rid_.erase(stale);
    count_refs(old, false);
    old.rid = 0;
    old.freed = true;
    old.buffer.reset();
    multimesh_moved(&old, &ignored);
    if (!multimesh_referenced(old.id)) {
      note_multimesh(old, frame);
      multimeshes_.erase(old.id);
    }
  }
  ++epoch_;
  Multimesh mm;
  mm.id = next_multimesh_id_++;
  mm.rid = rid;
  mm.buffer = std::make_shared<std::vector<float>>();  // 0 instances: an empty buffer
  multimesh_by_rid_[rid] = mm.id;
  out.known = true;
  out.accepted = true;
  out.changed = true;
  out.id = mm.id;
  out.version = mm.version;
  multimeshes_.emplace(mm.id, std::move(mm));
  return out;
}

// PM9 (late-arm multimesh adoption): an entry from the RenderingServer's read-backs, as the
// multimesh_* calls would have declared it. An unknown mesh is the entry's usual reason.
Mirror::MultimeshCall Mirror::multimesh_adopt(std::uint64_t rid, MultimeshAdopt a,
                                              std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  MultimeshCall out;
  if (!mm_options_.enabled || rid == 0 || multimesh_by_rid_.count(rid) != 0 ||
      a.instances < 0 || (a.format != 0 && a.format != 1)) {
    return out;
  }
  (void)frame;
  ++epoch_;
  Multimesh mm;
  mm.id = next_multimesh_id_++;
  mm.rid = rid;
  mm.adopted = true;
  mm.instances = a.instances;
  mm.format = a.format;
  mm.colors = a.colors;
  mm.custom = a.custom;
  mm.indirect = a.indirect;
  mm.visible = std::min(a.visible, a.instances);
  mm.custom_aabb = a.custom_aabb;
  mm.mesh_rid = a.mesh;
  const Mesh *mesh = peek_mesh(a.mesh);
  mm.unknown_mesh = a.mesh != 0 && mesh == nullptr;
  mm.mesh_id = mesh != nullptr ? mesh->id : 0;
  count_refs(mm, true);
  mm.buffer = std::make_shared<std::vector<float>>(std::move(a.buffer));  // the read-back, moved
  mm.too_large = mm.buffer->size() * sizeof(float) > mm_options_.max_payload_bytes;
  multimesh_by_rid_[rid] = mm.id;
  out.known = true;
  out.accepted = true;
  out.changed = true;
  out.id = mm.id;
  out.version = mm.version;
  multimeshes_.emplace(mm.id, std::move(mm));
  return out;
}

Mirror::MultimeshCall Mirror::multimesh_allocate_data(std::uint64_t rid, std::int32_t instances,
                                                      std::int32_t format, bool colors, bool custom,
                                                      bool indirect, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  MultimeshCall out;
  Multimesh *mm = multimesh_for(rid, "multimesh_allocate_data", frame, &out);
  if (mm == nullptr) {
    return out;
  }
  if (instances < 0 || (format != 0 && format != 1)) {
    ++stats_.multimesh_rejected;  // MultiMesh::set_instance_count refuses < 0; RS has two formats
    return out;
  }
  out.accepted = true;
  mm->indirect = indirect;
  mm->buffer_interpolated = false;  // rule 2: a re-allocate leaves multimesh-interpolated
  const bool same = mm->instances == instances && mm->format == format && mm->colors == colors &&
                    mm->custom == custom;
  if (!same) {
    // GLES3 _multimesh_allocate_data (mesh_storage.cpp:1536-1581): a new, unset buffer (reads back
    // as zeros, _multimesh_make_local), visible clamped with MIN; the custom AABB stays.
    mm->instances = instances;
    mm->format = format;
    mm->colors = colors;
    mm->custom = custom;
    mm->visible = std::min(mm->visible, mm->instances);
    const std::uint64_t floats =
        static_cast<std::uint64_t>(instances) * static_cast<std::uint64_t>(multimesh_stride(*mm));
    std::shared_ptr<std::vector<float>> before = std::move(mm->buffer);
    mm->too_large = floats * sizeof(float) > mm_options_.max_payload_bytes;
    if (!mm->too_large) {
      mm->buffer = std::make_shared<std::vector<float>>(static_cast<std::size_t>(floats), 0.0f);
    }
    const bool bytes_equal =
        before != nullptr && mm->buffer != nullptr && before->size() == mm->buffer->size() &&
        float_bits_equal(before->data(), mm->buffer->data(), before->size());
    if (!bytes_equal) {
      multimesh_buffer_moved(mm, frame);
    }
  }
  // GLES3 returns early on an identical shape (the buffer is kept); rule 2 moves the version of
  // every accepted allocate all the same.
  multimesh_moved(mm, &out);
  return out;
}

Mirror::MultimeshCall Mirror::multimesh_set_mesh(std::uint64_t rid, std::uint64_t mesh_rid,
                                                 std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  MultimeshCall out;
  Multimesh *mm = multimesh_for(rid, "multimesh_set_mesh", frame, &out);
  if (mm == nullptr) {
    return out;
  }
  out.accepted = true;
  // GLES3 _multimesh_set_mesh (:1589-1593): the same RID, or RID(), changes nothing.
  if (mesh_rid == 0 || mesh_rid == mm->mesh_rid) {
    ++stats_.multimesh_unchanged;
    return out;
  }
  mm->mesh_rid = mesh_rid;
  const Mesh *mesh = peek_mesh(mesh_rid);  // HC4b: a read, no mark
  count_refs(*mm, false);
  mm->unknown_mesh = mesh == nullptr;
  mm->mesh_id = mesh != nullptr ? mesh->id : 0;
  count_refs(*mm, true);
  multimesh_moved(mm, &out);
  return out;
}

Mirror::MultimeshCall Mirror::multimesh_instance_set_transform(
    std::uint64_t rid, std::int32_t index, const std::array<float, 12> &transform,
    std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  MultimeshCall out;
  Multimesh *mm = multimesh_for(rid, "multimesh_instance_set_transform", frame, &out);
  if (mm == nullptr) {
    return out;
  }
  if (index < 0 || index >= mm->instances || mm->format != 1) {
    ++stats_.multimesh_rejected;  // ERR_FAIL_INDEX, ERR_FAIL_COND(format != TRANSFORM_3D)
    return out;
  }
  out.accepted = true;
  if (multimesh_patch(mm, index, 0, transform.data(), 12, frame)) {
    multimesh_moved(mm, &out);
  } else {
    ++stats_.multimesh_unchanged;
  }
  return out;
}

Mirror::MultimeshCall Mirror::multimesh_instance_set_transform_2d(std::uint64_t rid,
                                                                  std::int32_t index,
                                                                  const Xform &t,
                                                                  std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  MultimeshCall out;
  Multimesh *mm = multimesh_for(rid, "multimesh_instance_set_transform_2d", frame, &out);
  if (mm == nullptr) {
    return out;
  }
  if (index < 0 || index >= mm->instances || mm->format != 0) {
    ++stats_.multimesh_rejected;  // ERR_FAIL_INDEX, ERR_FAIL_COND(format != TRANSFORM_2D)
    return out;
  }
  out.accepted = true;
  // GLES3 _multimesh_instance_set_transform_2d (:1769-1793): [xx, yx, 0, ox, xy, yy, 0, oy] with
  // Xform = (columns[0].x, columns[0].y, columns[1].x, columns[1].y, columns[2].x, columns[2].y).
  const float values[8] = {t[0], t[2], 0.0f, t[4], t[1], t[3], 0.0f, t[5]};
  if (multimesh_patch(mm, index, 0, values, 8, frame)) {
    multimesh_moved(mm, &out);
  } else {
    ++stats_.multimesh_unchanged;
  }
  return out;
}

Mirror::MultimeshCall Mirror::multimesh_instance_set_color(std::uint64_t rid, std::int32_t index,
                                                           const Color4 &color,
                                                           std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  MultimeshCall out;
  Multimesh *mm = multimesh_for(rid, "multimesh_instance_set_color", frame, &out);
  if (mm == nullptr) {
    return out;
  }
  if (index < 0 || index >= mm->instances || !mm->colors) {
    ++stats_.multimesh_rejected;  // ERR_FAIL_INDEX, ERR_FAIL_COND(!uses_colors)
    return out;
  }
  out.accepted = true;
  // set_buffer's layout: the colour right after the transform.
  const std::uint32_t at = mm->format == 1 ? 12u : 8u;
  if (multimesh_patch(mm, index, at, color.data(), 4, frame)) {
    multimesh_moved(mm, &out);
  } else {
    ++stats_.multimesh_unchanged;
  }
  return out;
}

Mirror::MultimeshCall Mirror::multimesh_instance_set_custom_data(std::uint64_t rid,
                                                                 std::int32_t index,
                                                                 const Color4 &color,
                                                                 std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  MultimeshCall out;
  Multimesh *mm = multimesh_for(rid, "multimesh_instance_set_custom_data", frame, &out);
  if (mm == nullptr) {
    return out;
  }
  if (index < 0 || index >= mm->instances || !mm->custom) {
    ++stats_.multimesh_rejected;  // ERR_FAIL_INDEX, ERR_FAIL_COND(!uses_custom_data)
    return out;
  }
  out.accepted = true;
  // set_buffer's layout: custom data after the colour (when colors).
  const std::uint32_t at = (mm->format == 1 ? 12u : 8u) + (mm->colors ? 4u : 0u);
  if (multimesh_patch(mm, index, at, color.data(), 4, frame)) {
    multimesh_moved(mm, &out);
  } else {
    ++stats_.multimesh_unchanged;
  }
  return out;
}

Mirror::MultimeshCall Mirror::multimesh_set_custom_aabb(std::uint64_t rid,
                                                        const std::array<float, 6> &aabb,
                                                        std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  MultimeshCall out;
  Multimesh *mm = multimesh_for(rid, "multimesh_set_custom_aabb", frame, &out);
  if (mm == nullptr) {
    return out;
  }
  out.accepted = true;
  if (float_bits_equal(mm->custom_aabb.data(), aabb.data(), 6)) {
    ++stats_.multimesh_unchanged;
    return out;
  }
  mm->custom_aabb = aabb;
  multimesh_moved(mm, &out);
  return out;
}

Mirror::MultimeshCall Mirror::multimesh_set_buffer(std::uint64_t rid, const float *data,
                                                   std::size_t count, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  MultimeshCall out;
  Multimesh *mm = multimesh_for(rid, "multimesh_set_buffer", frame, &out);
  if (mm == nullptr) {
    return out;
  }
  const std::uint64_t expected =
      static_cast<std::uint64_t>(mm->instances) * static_cast<std::uint64_t>(multimesh_stride(*mm));
  if (count != expected || (count != 0 && data == nullptr)) {
    ++stats_.multimesh_rejected;  // ERR_FAIL_COND(p_buffer.size() != instances * stride)
    return out;
  }
  out.accepted = true;
  if (mm->buffer == nullptr) {
    multimesh_moved(mm, &out);  // payload-too-large: no shadow to compare against
    return out;
  }
  if (float_bits_equal(mm->buffer->data(), data, count)) {
    ++stats_.multimesh_unchanged;  // an idle emitter re-sets its buffer: nothing moves
    return out;
  }
  if (mm->buffer.use_count() > 1) {
    mm->buffer = std::make_shared<std::vector<float>>(data, data + count);
  } else {
    std::atomic_thread_fence(std::memory_order_acquire);  // HC5: see multimesh_writable
    std::memcpy(mm->buffer->data(), data, count * sizeof(float));
  }
  multimesh_buffer_moved(mm, frame);
  multimesh_moved(mm, &out);
  return out;
}

Mirror::MultimeshCall Mirror::multimesh_set_buffer_interpolated(std::uint64_t rid,
                                                                const float *data,
                                                                std::size_t count,
                                                                std::size_t prev_count,
                                                                std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  MultimeshCall out;
  Multimesh *mm = multimesh_for(rid, "multimesh_set_buffer_interpolated", frame, &out);
  if (mm == nullptr) {
    return out;
  }
  // RendererMeshStorage::multimesh_set_buffer_interpolated (storage/mesh_storage.cpp:238-256):
  // both buffers must have the interpolator's size, instances x stride.
  const std::uint64_t expected =
      static_cast<std::uint64_t>(mm->instances) * static_cast<std::uint64_t>(multimesh_stride(*mm));
  if (count != expected || prev_count != expected || (count != 0 && data == nullptr)) {
    ++stats_.multimesh_rejected;
    return out;
  }
  out.accepted = true;
  mm->buffer_interpolated = true;
  if (mm->buffer != nullptr && !float_bits_equal(mm->buffer->data(), data, count)) {
    std::vector<float> *buffer = multimesh_writable(mm);
    std::memcpy(buffer->data(), data, count * sizeof(float));
    multimesh_buffer_moved(mm, frame);
  }
  multimesh_moved(mm, &out);  // rule 2: always
  return out;
}

Mirror::MultimeshCall Mirror::multimesh_set_physics_interpolated(std::uint64_t rid,
                                                                 bool interpolated,
                                                                 std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  MultimeshCall out;
  Multimesh *mm = multimesh_for(rid, "multimesh_set_physics_interpolated", frame, &out);
  if (mm == nullptr) {
    return out;
  }
  out.accepted = true;
  if (mm->physics_interpolated == interpolated) {
    ++stats_.multimesh_unchanged;
    return out;
  }
  mm->physics_interpolated = interpolated;
  multimesh_moved(mm, &out);
  return out;
}

Mirror::MultimeshCall Mirror::multimesh_set_visible_instances(std::uint64_t rid,
                                                              std::int32_t visible,
                                                              std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  MultimeshCall out;
  Multimesh *mm = multimesh_for(rid, "multimesh_set_visible_instances", frame, &out);
  if (mm == nullptr) {
    return out;
  }
  // GLES3 _multimesh_set_visible_instances (:2139-2159).
  if (visible < -1 || visible > mm->instances) {
    ++stats_.multimesh_rejected;
    return out;
  }
  out.accepted = true;
  if (mm->visible == visible) {
    ++stats_.multimesh_unchanged;
    return out;
  }
  mm->visible = visible;
  multimesh_moved(mm, &out);
  return out;
}

Mirror::MultimeshCall Mirror::multimesh_free(std::uint64_t rid, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  MultimeshCall out;
  Multimesh *mm = multimesh_for(rid, "free", frame, &out);
  if (mm == nullptr) {
    return out;
  }
  out.accepted = true;
  multimesh_by_rid_.erase(rid);
  count_refs(*mm, false);
  mm->rid = 0;
  mm->freed = true;
  mm->buffer.reset();
  multimesh_moved(mm, &out);  // rule 2: free always
  if (!multimesh_referenced(mm->id)) {
    note_multimesh(*mm, frame);  // its last state, before the entry leaves for good
    multimeshes_.erase(mm->id);
  }
  return out;
}

void Mirror::add_multimesh(std::uint64_t rid, std::uint64_t multimesh_rid, std::uint64_t texture,
                           std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  static const char kOp[] = "canvas_item_add_multimesh";
  Item *item = geometry_item(rid, kOp, frame);
  if (item == nullptr) {
    return;
  }
  Command command;
  const Multimesh *mm = mm_options_.enabled ? find_multimesh(multimesh_rid) : nullptr;
  if (mm == nullptr) {
    // Rule 7: a multimesh the capture never saw created (or RID()).
    command.kind = CommandKind::Unsupported;
    command.name = kOp;
    command.unsupported_reason = mm_options_.enabled ? UnsupportedCmdReason::UnknownMultimesh
                                                     : UnsupportedCmdReason::UnsupportedOp;
  } else {
    command.kind = CommandKind::AddMultimesh;
    command.multimesh = mm->id;
    geometry_texture(texture, kOp, *item, &command);
  }
  push_command(item, std::move(command), frame);
}

MultimeshEntry Mirror::wire_multimesh(const Multimesh &mm) const {
  MultimeshEntry out;
  out.id = mm.id;
  out.version = mm.version;
  out.origin = mm.adopted ? Origin::Adopted : Origin::Created;  // PM9
  if (mm.freed) {
    out.status = MultimeshStatus::Freed;  // rule 2's tombstone: every other field its default
    return out;
  }
  out.has_mesh = mm.mesh_id != 0 && !mm.unknown_mesh;
  out.mesh = out.has_mesh ? mm.mesh_id : 0;
  out.format = mm.format == 1 ? MultimeshFormat::ThreeD : MultimeshFormat::TwoD;
  out.colors = mm.colors;
  out.custom = mm.custom;
  out.instances = mm.instances;
  out.visible = mm.visible;
  out.custom_aabb = mm.custom_aabb;
  // Rule 2's reasons, the first that applies.
  out.has_reason = true;
  if (mm.format == 1) {
    out.reason = MultimeshReason::Multimesh3d;
  } else if (mm.indirect) {
    out.reason = MultimeshReason::MultimeshIndirect;
  } else if (mm.physics_interpolated || mm.buffer_interpolated) {
    out.reason = MultimeshReason::MultimeshInterpolated;
  } else if (mm.unknown_mesh) {
    out.reason = MultimeshReason::UnknownMesh;
  } else if (mm.too_large || mm.buffer == nullptr) {
    out.reason = MultimeshReason::PayloadTooLarge;
  } else {
    out.has_reason = false;
  }
  if (out.has_reason) {
    out.status = MultimeshStatus::Unsupported;
    return out;
  }
  out.buffer = mm.buffer;
  out.buffer_serial = mm.buffer_serial;
  return out;
}

void Mirror::note_multimesh(const Multimesh &mm, std::uint64_t frame) {
  if (!mm_options_.state_notes || mm.noted_version == mm.version) {
    return;
  }
  MultimeshStateNote note;
  note.frame = frame;
  note.rid = mm.rid;
  note.entry = wire_multimesh(mm);
  note.shadow = mm.buffer;
  multimesh_notes_.push_back(std::move(note));
}

std::vector<Mirror::MultimeshStateNote> Mirror::take_multimesh_states() {
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<MultimeshStateNote> out;
  out.swap(multimesh_notes_);
  return out;
}

}  // namespace rs
}  // namespace grc

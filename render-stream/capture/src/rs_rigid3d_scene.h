// The rigid3d version 4 world (render-stream.md "Version 4", "3D mesh payload, version 2"): a
// whole scene, whose meshes and textures are registered once and then named. Engine-free.
//
// A registration builds and hashes a body. A picture builds the block alone, from the bodies'
// names, so its cost follows the number of objects and not the size of what they show.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "rs_rigid3d_materials.h"

namespace grc::rs::rigid3d::scene {

inline constexpr std::size_t kMaxMeshes = 1024, kMaxTextures = 512, kMaxMaterials = 1024;
inline constexpr std::size_t kMaxObjects = 1024, kMaxSurfaces = 16;
inline constexpr std::uint32_t kMaxSide = 4096;
inline constexpr std::uint16_t kNoTexture = 65535;
inline constexpr const char *kMesh3dPayloadSchema = "render-stream-mesh3d/2";

// One surface, as the packed arrays of its vectors: three f32 a position, two a UV.
struct Surface {
  std::vector<std::uint8_t> positions, uvs, indices;  // little-endian f32, f32 and u32
};

struct Mesh : materials::Payload {  // render-stream-mesh3d/2
  std::uint8_t surfaces = 0;
};
using materials::Texture;

namespace detail {

inline bool finite(const std::vector<std::uint8_t> &floats) {
  for (std::size_t at = 0; at < floats.size(); at += 4) {
    float x;
    std::memcpy(&x, floats.data() + at, 4);
    if (!std::isfinite(x)) return false;
  }
  return true;
}

// Null when `surface` is a triangle list whose indices name its vertices.
inline const char *surface_refusal(const Surface &surface) {
  const std::size_t vertices = surface.positions.size() / 12, indices = surface.indices.size() / 4;
  if (surface.positions.size() % 12 || surface.uvs.size() != vertices * 8) return "a mesh needs one UV per vertex";
  if (surface.indices.size() % 4 || vertices < 3 || indices < 3 || indices % 3) return "a mesh surface is not a triangle list";
  if (!finite(surface.positions) || !finite(surface.uvs)) return "a mesh position or UV is not finite";
  for (std::size_t at = 0; at < surface.indices.size(); at += 4) {
    std::uint32_t index;
    std::memcpy(&index, surface.indices.data() + at, 4);
    if (index >= vertices) return "a mesh index is not below the vertex count";
  }
  return nullptr;
}

// Whether `pose` is finite and its basis is a rotation, as the receiver judges it.
inline bool valid_camera(Pose pose) {
  for (std::size_t n = 9; n < 12; ++n) {
    if (!std::isfinite(pose[n])) return false;
    pose[n] = 0;  // valid_pose's range is version 1's
  }
  return valid_pose(pose);
}

}  // namespace detail

// Null with `*why` when a rule of the payload fails or the body exceeds `max_payload_bytes`.
inline std::shared_ptr<const Mesh> make_mesh(const std::vector<Surface> &surfaces,
                                             std::uint64_t max_payload_bytes, const char **why) {
  if (surfaces.empty() || surfaces.size() > kMaxSurfaces) {
    *why = "a mesh has 1 to 16 surfaces";
    return {};
  }
  std::uint64_t size = 12 + 8 * surfaces.size();
  for (const Surface &surface : surfaces) {
    if (const char *refusal = detail::surface_refusal(surface)) {
      *why = refusal;
      return {};
    }
    size += surface.positions.size() + surface.uvs.size() + surface.indices.size();
  }
  if (size > max_payload_bytes || size > UINT32_MAX) {
    *why = "a mesh is larger than the session's payload limit";
    return {};
  }
  std::vector<std::uint8_t> body = {'G', 'R', 'G', '2', '\r', '\n', 0x1A, '\n'};
  body.reserve(size);
  materials::detail::put_u32(body, static_cast<std::uint32_t>(surfaces.size()));
  for (const Surface &surface : surfaces) {
    materials::detail::put_u32(body, static_cast<std::uint32_t>(surface.positions.size() / 12));
    materials::detail::put_u32(body, static_cast<std::uint32_t>(surface.indices.size() / 4));
  }
  for (const Surface &surface : surfaces) {
    for (const auto *part : {&surface.positions, &surface.uvs, &surface.indices})
      body.insert(body.end(), part->begin(), part->end());
  }
  Mesh mesh;
  mesh.surfaces = static_cast<std::uint8_t>(surfaces.size());
  return materials::detail::name_body(std::move(mesh), std::move(body), nullptr);
}

enum class Transparency : std::uint8_t { None = 0, Cutout = 1, Smooth = 2 };

// A picture as the host hands it over. Meshes and textures are registered handles.
struct Material {
  std::array<float, 4> color{};                // encoded sRGB and opacity
  std::array<float, 2> uv_offset{}, uv_scale{};
  float cutoff = 0;
  std::int64_t texture = 0;  // 0 is none
  bool two_sided = false, repeat = false;
  std::int64_t sampling = 0;
  std::int64_t transparency = 0;
};
struct Object {
  std::int64_t number = 0;
  Pose pose{};
  std::int64_t mesh = 0;
  std::vector<std::int64_t> materials;  // into View::materials, one for each surface
};
struct View {
  Pose camera{};
  double fov = 0, near_clip = 0, far_clip = 0;
  std::vector<Material> materials;
  std::vector<Object> objects;
};

// The registered bodies of one arm. Meshes and textures draw their handles from one counter, which
// never goes back in a process, so a handle that outlived its arm or its release names nothing.
class Resources {
 public:
  std::int64_t add(std::shared_ptr<const Mesh> mesh) { return insert(meshes_, std::move(mesh)); }
  std::int64_t add(std::shared_ptr<const Texture> texture) { return insert(textures_, std::move(texture)); }
  // A world or a sent picture that names the body keeps it.
  bool release(std::int64_t handle) { return meshes_.erase(handle) + textures_.erase(handle) != 0; }

 private:
  friend class World;
  template <typename T>
  std::int64_t insert(std::map<std::int64_t, std::shared_ptr<const T>> &table,
                      std::shared_ptr<const T> body) {
    table.emplace(++last_, std::move(body));
    return last_;
  }
  inline static std::int64_t last_ = 0;  // main thread only, as every registration is
  std::map<std::int64_t, std::shared_ptr<const Mesh>> meshes_;
  std::map<std::int64_t, std::shared_ptr<const Texture>> textures_;
};

class World : public WorldBlock {
 public:
  // Null with `*why` when a rule of the block fails. The mesh and texture tables are in the order
  // of registration and the material table in the view's, without the entries no object uses, so
  // an unchanged scene keeps its indices. Objects may come in any order.
  static std::shared_ptr<const World> make(const View &view, const Resources &resources,
                                           std::uint64_t generation, std::uint64_t max_payload_bytes,
                                           const char **why) {
    const auto refuse = [&](const char *reason) {
      *why = reason;
      return std::shared_ptr<const World>();
    };
    const auto fov = static_cast<float>(view.fov), near_clip = static_cast<float>(view.near_clip),
               far_clip = static_cast<float>(view.far_clip);
    if (!generation) return refuse("no registration");
    if (!detail::valid_camera(view.camera)) return refuse("the camera pose is not a rotation and origin");
    // The comparisons are false for NaN, so it is refused.
    if (!(fov > 0 && fov < 180 && near_clip > 0 && far_clip > near_clip && std::isfinite(far_clip)))
      return refuse("the camera projection is out of range");
    if (view.objects.size() > kMaxObjects) return refuse("more than 1024 objects");

    std::vector<const Object *> objects;
    objects.reserve(view.objects.size());
    for (const Object &object : view.objects) objects.push_back(&object);
    std::sort(objects.begin(), objects.end(),
              [](const Object *a, const Object *b) { return a->number < b->number; });
    std::map<std::int64_t, std::uint16_t> mesh_index, texture_index;
    std::vector<std::uint16_t> material_index(view.materials.size(), kUnused);
    std::int64_t last = 0;
    for (const Object *object : objects) {
      if (object->number <= last || object->number > std::int64_t{UINT32_MAX})
        return refuse("object numbers are not unique in 1 to 4294967295");
      last = object->number;
      for (float x : object->pose)
        if (!std::isfinite(x)) return refuse("an object pose is not finite");
      const auto mesh = resources.meshes_.find(object->mesh);
      if (mesh == resources.meshes_.end()) return refuse("an object names no registered mesh");
      if (object->materials.size() != mesh->second->surfaces) return refuse("an object needs one material per surface");
      mesh_index[object->mesh] = 0;
      for (std::int64_t n : object->materials) {
        if (n < 0 || static_cast<std::uint64_t>(n) >= view.materials.size()) return refuse("a material index is out of range");
        material_index[static_cast<std::size_t>(n)] = 0;
      }
    }

    std::shared_ptr<World> world(new World(generation, max_payload_bytes));
    std::vector<std::uint8_t> materials;
    std::size_t material_count = 0;
    for (std::size_t n = 0; n < view.materials.size(); ++n) {
      if (material_index[n] == kUnused) continue;
      const Material &m = view.materials[n];
      if (m.texture) texture_index[m.texture] = 0;
      if (material_count == kMaxMaterials) return refuse("more than 1024 materials");
      material_index[n] = static_cast<std::uint16_t>(material_count++);
    }
    std::vector<std::uint8_t> meshes, textures;
    if (!world->table(resources.meshes_, mesh_index, kMaxMeshes, meshes,
                      [&](const Mesh &mesh) { meshes.push_back(mesh.surfaces); }))
      return refuse("more than 1024 meshes");
    const std::size_t mesh_count = world->payloads_.size();
    if (!world->table(resources.textures_, texture_index, kMaxTextures, textures,
                      [&](const Texture &texture) {
                        materials::detail::put_u16(textures, texture.width);
                        materials::detail::put_u16(textures, texture.height);
                      }))
      return refuse("a material names no registered texture, or there are more than 512");
    const std::size_t texture_count = world->payloads_.size() - mesh_count;

    for (std::size_t n = 0; n < view.materials.size(); ++n) {
      if (material_index[n] == kUnused) continue;
      const Material &m = view.materials[n];
      for (float c : m.color)
        if (!(c >= 0 && c <= 1)) return refuse("a material color is outside 0 to 1");
      for (float x : {m.uv_offset[0], m.uv_offset[1], m.uv_scale[0], m.uv_scale[1]})
        if (!std::isfinite(x)) return refuse("a texture offset or scale is not finite");
      if (!(m.cutoff >= 0 && m.cutoff <= 1)) return refuse("a cutout limit is outside 0 to 1");
      if (m.sampling < 0 || m.sampling > 3) return refuse("unknown sampling");
      if (m.transparency == static_cast<std::int64_t>(Transparency::Smooth)) return refuse("smooth transparency is not supported yet");
      if (m.transparency < 0 || m.transparency > 2) return refuse("unknown transparency");
      for (float c : m.color) materials::detail::put_f32(materials, c);
      for (float x : m.uv_offset) materials::detail::put_f32(materials, x);
      for (float x : m.uv_scale) materials::detail::put_f32(materials, x);
      materials::detail::put_f32(materials, m.cutoff);
      materials::detail::put_u16(materials, m.texture ? texture_index[m.texture] : kNoTexture);
      for (int value : {int(m.two_sided), int(m.repeat), int(m.sampling), int(m.transparency)})
        materials.push_back(static_cast<std::uint8_t>(value));
    }

    std::vector<std::uint8_t> &out = world->bytes_;
    out.reserve(68 + meshes.size() + textures.size() + materials.size() + 64 * objects.size());
    for (float x : view.camera) materials::detail::put_f32(out, x);
    for (float x : {fov, near_clip, far_clip}) materials::detail::put_f32(out, x);
    for (std::size_t count : {mesh_count, texture_count, material_count, objects.size()})
      materials::detail::put_u16(out, static_cast<std::uint16_t>(count));
    for (const auto *part : {&meshes, &textures, &materials}) out.insert(out.end(), part->begin(), part->end());
    for (const Object *object : objects) {
      materials::detail::put_u32(out, static_cast<std::uint32_t>(object->number));
      for (float x : object->pose) materials::detail::put_f32(out, x);
      materials::detail::put_u16(out, mesh_index[object->mesh]);
      for (std::int64_t n : object->materials)
        materials::detail::put_u16(out, material_index[static_cast<std::size_t>(n)]);
    }
    return world;
  }

 private:
  static constexpr std::uint16_t kUnused = 65535;  // above every limit

  World(std::uint64_t gen, std::uint64_t max_bytes) : WorldBlock(4, gen, max_bytes) {}

  // Writes the entries of `used` in the order of their handles and gives each its index. Two
  // handles of one content share an entry. False when a handle is not registered or there are
  // more than `max` entries.
  template <typename T, typename Tail>
  bool table(const std::map<std::int64_t, std::shared_ptr<const T>> &registered,
             std::map<std::int64_t, std::uint16_t> &used, std::size_t max,
             std::vector<std::uint8_t> &out, Tail tail) {
    std::map<std::array<std::uint8_t, 32>, std::uint16_t> seen;
    for (auto &[handle, index] : used) {
      const auto it = registered.find(handle);
      if (it == registered.end()) return false;
      const T &body = *it->second;
      const auto [entry, added] = seen.emplace(body.digest, static_cast<std::uint16_t>(seen.size()));
      index = entry->second;
      if (!added) continue;
      if (seen.size() > max) return false;
      out.insert(out.end(), body.digest.begin(), body.digest.end());
      materials::detail::put_u32(out, static_cast<std::uint32_t>(body.body->identity_size()));
      tail(body);
      payloads_.push_back(it->second);
    }
    return true;
  }
};

}  // namespace grc::rs::rigid3d::scene

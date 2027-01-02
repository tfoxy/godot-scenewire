// The rigid3d version 3 world (render-stream.md "Rigid3D world", "3D mesh payload"):
// a block that names meshes and textures, and the payload bodies those names address.
// Engine-free. Version 1's World, which carries its quads inline, is in rs_rigid3d.h.
//
// The bodies live in the payload map of the snapshot that names them (attach_world), so serving,
// retirement, the budget and the at-rest coding are the ones every payload has.
#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "rs_captured.h"
#include "rs_payload_rest.h"
#include "rs_rigid3d.h"
#include "rs_sha256.h"
#include "rs_texture_payload.h"

namespace grc::rs::rigid3d::materials {

inline constexpr std::size_t kMaxMeshes = 2, kMaxTextures = 2, kMaxObjects = 4;
inline constexpr std::size_t kMaxVertices = 1024, kMaxIndices = 3072;
inline constexpr std::uint32_t kMaxSide = 256;
inline constexpr std::uint8_t kNoTexture = 255;
inline constexpr const char *kMesh3dPayloadSchema = "render-stream-mesh3d/1";

// One immutable body and the name it is addressed by. Each registration builds and hashes
// its bodies again, and a body the current world already names is then reused. The body
// is held as any payload of its kind is: a texture long enough to code is coded at rest,
// a mesh never is (rs_payload_rest.h).
struct Payload {
  std::array<std::uint8_t, 32> digest{};  // SHA-256 of the whole body, as the block holds it
  std::string hash;                       // the digest as 64 lowercase hex, PayloadMap's key
  PayloadPtr body;
};
struct Mesh : Payload {};  // render-stream-mesh3d/1
struct Texture : Payload {  // render-stream-texture/1, RGBA8 without mipmaps
  std::uint16_t width = 0, height = 0;
};

namespace detail {

inline void put_u16(std::vector<std::uint8_t> &out, std::uint16_t v) {
  out.push_back(static_cast<std::uint8_t>(v));
  out.push_back(static_cast<std::uint8_t>(v >> 8));
}

inline void put_u32(std::vector<std::uint8_t> &out, std::uint32_t v) {
  for (unsigned shift = 0; shift < 32; shift += 8)
    out.push_back(static_cast<std::uint8_t>(v >> shift));
}

inline void put_f32(std::vector<std::uint8_t> &out, float v) {
  put_u32(out, std::bit_cast<std::uint32_t>(v));
}

// `current` is the world the new one replaces, or null. A body it already names is returned
// as it is, so it stays one object and is not coded again. The hash covers the whole body,
// magic included, so a payload found under it is of kind T.
template <typename T>
std::shared_ptr<const T> name_body(T payload, std::vector<std::uint8_t> &&body,
                                   const WorldBlock *current) {
  Sha256 hasher;
  hasher.update(body.data(), body.size());
  payload.digest = hasher.finish();
  if (current) {
    for (const auto &held : current->payloads())
      if (held->digest == payload.digest) return std::static_pointer_cast<const T>(held);
  }
  payload.hash = sha256_hex(payload.digest);
  payload.body = std::make_shared<PayloadBytes>(std::move(body));
  code_at_rest(&payload.body);  // here, where the body is built and not yet shared
  return std::make_shared<const T>(std::move(payload));
}

// The place of `entry` in a table kept in order of first use, one entry per hash. False when
// it is new and the table is full, or its body is longer than the session allows.
template <typename T>
bool table_index(std::vector<std::shared_ptr<const T>> &table, const std::shared_ptr<const T> &entry,
                 std::size_t max_entries, std::uint64_t max_payload_bytes, std::uint8_t *index) {
  std::size_t at = 0;
  while (at < table.size() && table[at]->digest != entry->digest) ++at;
  if (at == table.size()) {
    if (at == max_entries || entry->body->identity_size() > max_payload_bytes) return false;
    table.push_back(entry);
  }
  *index = static_cast<std::uint8_t>(at);
  return true;
}

}  // namespace detail

// A triangle list, clockwise from the front. Null when a count, a value or an index is outside
// the payload's rules. `current`: see detail::name_body.
inline std::shared_ptr<const Mesh> make_mesh(std::span<const std::array<float, 3>> positions,
                                             std::span<const std::array<float, 2>> uvs,
                                             std::span<const std::uint32_t> indices,
                                             const WorldBlock *current = nullptr) {
  const std::size_t vertices = positions.size(), count = indices.size();
  if (vertices < 3 || vertices > kMaxVertices || uvs.size() != vertices || count < 3 ||
      count > kMaxIndices || count % 3 != 0) return {};
  // The comparisons are false for NaN, so it is refused with the infinities.
  for (const auto &position : positions)
    for (float x : position)
      if (!(std::abs(x) <= 4)) return {};
  for (const auto &uv : uvs)
    for (float x : uv)
      if (!(x >= 0 && x <= 1)) return {};
  for (std::uint32_t index : indices)
    if (index >= vertices) return {};

  std::vector<std::uint8_t> body = {'G', 'R', 'G', '1', '\r', '\n', 0x1A, '\n'};
  body.reserve(16 + 20 * vertices + 4 * count);
  detail::put_u32(body, static_cast<std::uint32_t>(vertices));
  detail::put_u32(body, static_cast<std::uint32_t>(count));
  for (const auto &position : positions)
    for (float x : position) detail::put_f32(body, x);
  for (const auto &uv : uvs)
    for (float x : uv) detail::put_f32(body, x);
  for (std::uint32_t index : indices) detail::put_u32(body, index);
  return detail::name_body(Mesh{}, std::move(body), current);
}

// Level zero of an RGBA8 image, rows from the top. Null when a side is outside 1..`max_side` or
// the data length is not the image's. `current`: see detail::name_body.
inline std::shared_ptr<const Texture> make_texture(std::uint32_t width, std::uint32_t height,
                                                   std::span<const std::uint8_t> rgba,
                                                   const WorldBlock *current = nullptr,
                                                   std::uint32_t max_side = kMaxSide) {
  if (width < 1 || width > max_side || height < 1 || height > max_side ||
      rgba.size() != std::size_t{4} * width * height) return {};
  Texture texture;
  texture.width = static_cast<std::uint16_t>(width);
  texture.height = static_cast<std::uint16_t>(height);
  return detail::name_body(std::move(texture),
                           encode_payload(image_format_from_name("RGBA8"), width, height, false,
                                          rgba.data(), rgba.size()),
                           current);
}

enum class Kind : std::uint8_t { Flat = 1, Cutout = 2 };

struct Object {
  Pose pose{};
  std::shared_ptr<const Mesh> mesh;
  Kind kind = Kind::Flat;
  std::array<float, 3> color{};
  std::shared_ptr<const Texture> texture;  // cutout only
};

struct View {
  Pose camera{};
  float fov = 0, near_clip = 0, far_clip = 0;
  std::array<Object, kMaxObjects> objects{};
  std::size_t count = 0;
};

// The validated, complete wire block of one registration, with the bodies it names.
class World : public WorldBlock {
 public:
  // Null when any rule of the block fails. `max_payload_bytes` is the session's
  // resources.max_payload_bytes, an inclusive limit on each named body.
  static std::shared_ptr<const World> make(const View &view, std::uint64_t generation,
                                           std::uint64_t max_payload_bytes) {
    if (!generation || view.count > kMaxObjects || !valid_pose(view.camera) || view.fov != 90 ||
        view.near_clip != 0.1f || view.far_clip != 20) return {};
    std::vector<std::shared_ptr<const Mesh>> meshes;
    std::vector<std::shared_ptr<const Texture>> textures;
    std::vector<std::uint8_t> objects;
    objects.reserve(63 * view.count);
    for (std::size_t n = 0; n < view.count; ++n) {
      const Object &object = view.objects[n];
      const bool cutout = object.kind == Kind::Cutout;
      if (!valid_pose(object.pose) || !object.mesh || (!cutout && object.kind != Kind::Flat) ||
          cutout != bool(object.texture)) return {};
      for (float c : object.color)
        if (!(c >= 0 && c <= 1)) return {};
      std::uint8_t mesh = 0, texture = kNoTexture;
      if (!detail::table_index(meshes, object.mesh, kMaxMeshes, max_payload_bytes, &mesh) ||
          (cutout && !detail::table_index(textures, object.texture, kMaxTextures,
                                          max_payload_bytes, &texture))) return {};
      for (float x : object.pose) detail::put_f32(objects, x);
      objects.push_back(mesh);
      objects.push_back(static_cast<std::uint8_t>(object.kind));
      for (float c : object.color) detail::put_f32(objects, c);
      objects.push_back(texture);
    }

    std::shared_ptr<World> world(new World(generation, max_payload_bytes));
    std::vector<std::uint8_t> &out = world->bytes_;
    out.reserve(63 + 36 * meshes.size() + 40 * textures.size() + objects.size());
    for (float x : view.camera) detail::put_f32(out, x);
    detail::put_f32(out, view.fov);
    detail::put_f32(out, view.near_clip);
    detail::put_f32(out, view.far_clip);
    auto entry = [&](const std::shared_ptr<const Payload> &payload) {
      out.insert(out.end(), payload->digest.begin(), payload->digest.end());
      detail::put_u32(out, static_cast<std::uint32_t>(payload->body->identity_size()));
      world->payloads_.push_back(payload);
    };
    out.push_back(static_cast<std::uint8_t>(meshes.size()));
    for (const auto &mesh : meshes) entry(mesh);
    out.push_back(static_cast<std::uint8_t>(textures.size()));
    for (const auto &texture : textures) {
      entry(texture);
      detail::put_u16(out, texture->width);
      detail::put_u16(out, texture->height);
    }
    out.push_back(static_cast<std::uint8_t>(view.count));
    out.insert(out.end(), objects.begin(), objects.end());
    return world;
  }

 private:
  World(std::uint64_t gen, std::uint64_t max_bytes) : WorldBlock(3, gen, max_bytes) {}
};

// A registration as the host hands it over, before any body is built.
struct MeshData {
  std::vector<std::array<float, 3>> vertices;
  std::vector<std::array<float, 2>> uvs;
  std::vector<std::uint32_t> indices;
};
struct TextureData {
  std::uint32_t width = 0, height = 0;
  std::vector<std::uint8_t> data;  // RGBA8, rows from the top
};
struct ObjectData {
  Pose pose{};
  std::int64_t mesh = 0;
  std::array<float, 4> color{};  // RGBA; alpha must be 1
  std::int64_t texture = -1;     // -1 is flat
};
struct ViewData {
  Pose camera{};
  float fov = 0, near_clip = 0, far_clip = 0;
  std::vector<MeshData> meshes;
  std::vector<TextureData> textures;
  std::vector<ObjectData> objects;
};

// The world of one registration. Null when the view is invalid: a list above its limit, an index
// outside its list, an entry no object uses, a color alpha other than 1, a body outside its
// payload's rules or above `max_payload_bytes`, or any rule of World::make. A view that lists a
// texture is invalid too when `permitted_formats`, the formats the session announces, has no RGBA8:
// every world texture is sent as RGBA8. A body that `current` already names is reused.
inline std::shared_ptr<const World> register_world(const ViewData &data, std::uint64_t generation,
                                                   std::uint64_t max_payload_bytes,
                                                   const std::vector<std::string> &permitted_formats,
                                                   const WorldBlock *current) {
  if (data.meshes.size() > kMaxMeshes || data.textures.size() > kMaxTextures ||
      data.objects.size() > kMaxObjects) return {};
  if (!data.textures.empty() &&
      std::find(permitted_formats.begin(), permitted_formats.end(), "RGBA8") ==
          permitted_formats.end()) return {};
  const auto mesh_count = static_cast<std::int64_t>(data.meshes.size());
  const auto texture_count = static_cast<std::int64_t>(data.textures.size());
  std::array<bool, kMaxMeshes> mesh_used{};
  std::array<bool, kMaxTextures> texture_used{};
  for (const ObjectData &object : data.objects) {
    if (object.mesh < 0 || object.mesh >= mesh_count || object.texture < -1 ||
        object.texture >= texture_count || object.color[3] != 1) return {};
    mesh_used[static_cast<std::size_t>(object.mesh)] = true;
    if (object.texture >= 0) texture_used[static_cast<std::size_t>(object.texture)] = true;
  }

  std::array<std::shared_ptr<const Mesh>, kMaxMeshes> meshes;
  std::array<std::shared_ptr<const Texture>, kMaxTextures> textures;
  for (std::size_t n = 0; n < data.meshes.size(); ++n) {
    const MeshData &mesh = data.meshes[n];
    if (!mesh_used[n]) return {};
    meshes[n] = make_mesh(mesh.vertices, mesh.uvs, mesh.indices, current);
    if (!meshes[n]) return {};
  }
  for (std::size_t n = 0; n < data.textures.size(); ++n) {
    const TextureData &texture = data.textures[n];
    if (!texture_used[n]) return {};
    textures[n] = make_texture(texture.width, texture.height, texture.data, current);
    if (!textures[n]) return {};
  }

  View view;
  view.camera = data.camera;
  view.fov = data.fov;
  view.near_clip = data.near_clip;
  view.far_clip = data.far_clip;
  view.count = data.objects.size();
  for (std::size_t n = 0; n < view.count; ++n) {
    const ObjectData &from = data.objects[n];
    Object &object = view.objects[n];
    object.pose = from.pose;
    object.mesh = meshes[static_cast<std::size_t>(from.mesh)];
    object.color = {from.color[0], from.color[1], from.color[2]};
    if (from.texture >= 0) {
      object.kind = Kind::Cutout;
      object.texture = textures[static_cast<std::size_t>(from.texture)];
    }
  }
  return World::make(view, generation, max_payload_bytes);
}

}  // namespace grc::rs::rigid3d::materials

namespace grc::rs::rigid3d {

// Gives a snapshot its world, and holds the bodies the world names in the snapshot's payload map,
// from which they are served for as long as that map is. A body the map already holds under the
// same hash stays. A version 1 world names no body, so it leaves the map as it was.
inline void attach_world(Captured &snapshot, std::shared_ptr<const WorldBlock> world) {
  snapshot.rigid3d = std::move(world);
  if (!snapshot.rigid3d) return;
  for (const auto &payload : snapshot.rigid3d->payloads())
    snapshot.payloads.emplace(payload->hash, payload->body);
}

}  // namespace grc::rs::rigid3d

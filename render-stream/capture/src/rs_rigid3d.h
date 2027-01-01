#pragma once

#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace grc::rs::rigid3d {

namespace materials { struct Payload; }  // rs_rigid3d_materials.h

using Pose = std::array<float, 12>;  // Row-major basis, then global origin.
struct Mesh {
  Pose pose{};
  std::array<float, 12> vertices{};
  std::array<std::uint8_t, 6> indices{};
  std::uint8_t color = 0;
};

struct View {
  Pose camera{};
  float fov = 0, near_clip = 0, far_clip = 0;
  std::array<Mesh, 2> meshes{};
  std::size_t count = 0;
};

inline bool valid_pose(const Pose &pose) {
  for (float x : pose) {
    if (!std::isfinite(x)) return false;
  }
  for (std::size_t i = 9; i < 12; ++i) {
    if (std::abs(pose[i]) > 32) return false;
  }
  // Check the actual wire floats in binary64, just as the receiver does.
  const double a = pose[0], b = pose[1], c = pose[2];
  const double d = pose[3], e = pose[4], f = pose[5];
  const double g = pose[6], h = pose[7], i = pose[8];
  constexpr double tolerance = 0.0001;
  for (std::size_t r = 0; r < 9; r += 3) {
    for (std::size_t s = 0; s <= r; s += 3) {
      const double dot = double(pose[r]) * pose[s] + double(pose[r + 1]) * pose[s + 1] +
                         double(pose[r + 2]) * pose[s + 2];
      if (std::abs(dot - (r == s ? 1.0 : 0.0)) > tolerance) return false;
    }
  }
  const double det = a * (e * i - f * h) + b * (f * g - d * i) + c * (d * h - e * g);
  return std::abs(det - 1.0) <= tolerance;
}

// What a snapshot and the codec hold of either layout's registration: the complete wire block
// and the bodies it names. A session takes only a world of its own layout.
class WorldBlock {
 public:
  const int version;  // of the layout: 1, or 2 for the sessions of versions 2 and 3
  const std::uint64_t generation;
  // The session limit a version 2 world's bodies were checked against. 0 for version 1.
  const std::uint64_t max_payload_bytes;
  const std::vector<std::uint8_t> &bytes() const { return bytes_; }
  // The bodies the block names, each once: meshes, then textures, in table order. None for
  // version 1, which holds its quads inline.
  const std::vector<std::shared_ptr<const materials::Payload>> &payloads() const { return payloads_; }

 protected:
  WorldBlock(int world_version, std::uint64_t gen, std::uint64_t max_bytes)
      : version(world_version), generation(gen), max_payload_bytes(max_bytes) {}
  std::vector<std::uint8_t> bytes_;
  std::vector<std::shared_ptr<const materials::Payload>> payloads_;
};

// Version 1. Freeze once at registration. The worker only sees a validated, complete wire block.
class World : public WorldBlock {
 public:
  static std::shared_ptr<const World> make(const View &view, std::uint64_t generation) {
    if (!generation || view.count > view.meshes.size() || !valid_pose(view.camera) ||
        view.fov != 90 || view.near_clip != 0.1f || view.far_clip != 20) return {};
    for (std::size_t n = 0; n < view.count; ++n) {
      const Mesh &m = view.meshes[n];
      const float a = m.vertices[3], b = m.vertices[1];
      if (!valid_pose(m.pose) || !(a >= 0.125f && a <= 4 && b >= 0.125f && b <= 4) ||
          m.vertices != std::array<float, 12>{-a,b,0, a,b,0, a,-b,0, -a,-b,0} ||
          m.indices != std::array<std::uint8_t, 6>{0,1,2,0,2,3} ||
          (m.color != 1 && m.color != 2)) return {};
    }
    return std::shared_ptr<const World>(new World(view, generation));
  }

 private:
  World(const View &view, std::uint64_t gen) : WorldBlock(1, gen, 0) {
    bytes_.reserve(61 + 103 * view.count);
    auto scalar = [this](float x) {
      const auto bits = std::bit_cast<std::uint32_t>(x);
      for (unsigned shift = 0; shift < 32; shift += 8)
        bytes_.push_back(static_cast<std::uint8_t>(bits >> shift));
    };
    for (float x : view.camera) scalar(x);
    scalar(view.fov);
    scalar(view.near_clip);
    scalar(view.far_clip);
    bytes_.push_back(static_cast<std::uint8_t>(view.count));
    for (std::size_t n = 0; n < view.count; ++n) {
      const Mesh &m = view.meshes[n];
      for (float x : m.pose) scalar(x);
      for (float x : m.vertices) scalar(x);
      bytes_.insert(bytes_.end(), m.indices.begin(), m.indices.end());
      bytes_.push_back(m.color);
    }
  }
};

}  // namespace grc::rs::rigid3d

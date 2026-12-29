#pragma once

#include "rs_mesh_payload.h"
#include "rs_skeleton_round.h"

namespace grc::rs::skeleton {

// Read positions from the current GRM1 body. Region writes leave its AABB stale.
// Bones precede weights within each vertex, even with eight influences.
inline Box points(const std::uint8_t *body, std::size_t size, std::uint64_t format,
                  std::size_t count) {
  Box box;
  const std::size_t half = (format & kArrayFlagUse8BoneWeights) ? 16 : 8;
  const std::size_t stride = 8 + ((format & kArrayFormatColor) ? 4 : 0) +
                             ((format & kArrayFormatTexUv) ? 8 : 0);
  if (!body || size < 40 || !count || count > (size - 40) / (stride + 2 * half) ||
      !(format & kArrayFlagUse2dVertices) || !(format & kArrayFormatWeights)) {
    box.known = false;
    return box;
  }
  const auto *vertex = body + 40;
  const auto *skin = vertex + count * stride;
  for (std::size_t i = 0; i < count; ++i) {
    float xy[2];
    std::memcpy(xy, vertex + i * 8, 8);
    box.add({xy[0], xy[1]});
    std::uint16_t weights[4];
    std::memcpy(weights, skin + (2 * i + 1) * half, 8);
    if (weights[0] + weights[1] + weights[2] + weights[3] > 65535 + 4) box.known = false;
  }
  return box;
}

}  // namespace grc::rs::skeleton

// The reduced image of an `astc4096` variant (render-stream.md "Textures and variants"): its size, its
// texels, and an opacity proof of it in the texture's own dimensions.
//
// Everything here is integer arithmetic, so every platform makes the same bytes. No engine types.
#ifndef GRC_RS_ASTC_REDUCE_H
#define GRC_RS_ASTC_REDUCE_H

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "rs_page_allocator.h"

namespace grc::rs::astc {

// The longest side of a reduced image. A texture without a longer side has none.
inline constexpr std::uint32_t kReducedSide = 4096;

struct Size {
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  bool operator==(const Size &) const = default;
};

// The longest side becomes kReducedSide, the other keeps the ratio rounded half up, and at least 1.
// Meaningful only for an image with a side over kReducedSide.
constexpr Size reduced_size(std::uint32_t width, std::uint32_t height) {
  const std::uint64_t longest = std::max<std::uint32_t>(1, std::max(width, height));
  const auto side = [longest](std::uint32_t n) {
    return static_cast<std::uint32_t>(
        std::max<std::uint64_t>(1, (2 * std::uint64_t{n} * kReducedSide + longest) / (2 * longest)));
  };
  return {side(width), side(height)};
}

// No larger side fits the 32-bit row sums.
inline constexpr std::uint32_t kMaxAverageSide = 65535;

// Resizes straight RGBA8 down to `to` by area average. A texel covers its exact area of the source,
// fractional edges included. Alpha is the plain average. Colour is weighted by alpha, so transparent
// texels do not bleed into their neighbours; where the whole area is transparent it is the plain
// average. Rounds half up. False when a side is 0, grows or exceeds kMaxAverageSide.
bool area_average(const std::uint8_t *rgba, Size from, Size to, PageBytes *out);

// The levels of a reduced image: level 0 resized from the texture's, then, under `mipmaps`, each
// max(1, side >> level) level from the one before it, down to 1x1. False as area_average().
bool reduced_levels(const std::uint8_t *rgba, Size from, bool mipmaps, std::vector<PageBytes> *levels);

// A GOM1 proof in the dimensions of the texture `full`, from the alpha classes of its reduced image: 255
// opaque, 0 transparent, anything else neither. A cell is proven when every reduced texel under its area,
// and one more on each side for filtering, is of that class. Empty on a wrong shape.
PageBytes reduced_opacity(const PageBytes &alpha, Size reduced, Size full);

}  // namespace grc::rs::astc

#endif  // GRC_RS_ASTC_REDUCE_H

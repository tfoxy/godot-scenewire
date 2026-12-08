#ifndef GRC_RS_OPACITY_H
#define GRC_RS_OPACITY_H

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace grc::rs {
// GOM1 level-0 proof, cell_log2=2. Other channels and lower mip levels are irrelevant.
// An absent alpha channel is exactly opaque. Invalid input produces no proof.
template <typename Bytes = std::vector<std::uint8_t>>
inline Bytes encode_opacity(std::uint32_t width, std::uint32_t height,
    const std::uint8_t *pixels, std::size_t bytes, unsigned stride, int alpha) {
  if (!width || !height || !pixels || !stride || alpha >= static_cast<int>(stride) ||
      static_cast<std::uint64_t>(width) * height > bytes / stride) return {};
  Bytes out{'G', 'O', 'M', '1', 13, 10, 26, 10};
  for (auto n : {width, height})
    for (unsigned i = 0; i < 4; ++i) out.push_back(n >> (8 * i));
  out.push_back(2);
  out.push_back(0);
  const std::size_t bw = (static_cast<std::size_t>(width) + 31) / 32;
  const std::size_t bh = (static_cast<std::size_t>(height) + 31) / 32;
  out.resize(18 + (bw * bh + 3) / 4, 0);
  bool whole_opaque = true, whole_zero = true;
  for (std::size_t by = 0; by < bh; ++by) for (std::size_t bx = 0; bx < bw; ++bx) {
    bool opaque = true, zero = true;
    std::uint64_t mask = 0;
    for (unsigned cy = 0; cy < 8; ++cy) for (unsigned cx = 0; cx < 8; ++cx) {
      const std::size_t x0 = bx * 32 + cx * 4, y0 = by * 32 + cy * 4;
      bool cell = x0 < width && y0 < height;
      for (std::size_t y = y0; y < std::min<std::size_t>(y0 + 4, height); ++y)
        for (std::size_t x = x0; x < std::min<std::size_t>(x0 + 4, width); ++x) {
          const auto a = alpha < 0 ? 255 : pixels[(y * width + x) * stride + alpha];
          cell = cell && a == 255;
          opaque = opaque && a == 255;
          zero = zero && a == 0;
        }
      if (cell) mask |= std::uint64_t(1) << (cy * 8 + cx);
    }
    whole_opaque = whole_opaque && opaque;
    whole_zero = whole_zero && zero;
    const unsigned cls = opaque ? 1 : zero ? 2 : mask ? 3 : 0;
    const std::size_t i = by * bw + bx;
    out[18 + i / 4] |= cls << (2 * (i % 4));
    if (cls == 3) for (unsigned b = 0; b < 8; ++b) out.push_back(mask >> (8 * b));
  }
  if (whole_opaque || whole_zero) {
    out.resize(18);
    out[17] = whole_opaque ? 1 : 2;
  }
  return out;
}
}  // namespace grc::rs
#endif

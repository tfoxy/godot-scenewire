#include "rs_texture_preview.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>

namespace grc::rs {
namespace {

std::uint32_t dimension(std::uint32_t n, std::uint32_t cap, std::uint32_t longest) {
  const std::uint64_t product = std::uint64_t(n) * cap;
  const auto q = product / longest, r = product % longest;
  return static_cast<std::uint32_t>(std::max<std::uint64_t>(
      1, q + (2 * r > longest || (2 * r == longest && q % 2))));
}

std::uint32_t edge(std::uint32_t i, std::uint32_t n, std::uint32_t d) {
  return static_cast<std::uint32_t>((2 * std::uint64_t(i) * n + d) / (2 * d));
}

std::uint8_t quantize(double x) {
  // Quantize explicitly to nearest-even rather than depending on the caller's rounding mode.
  x = std::clamp(x, 0., 255.);
  const double q = std::floor(x), r = x - q;
  return static_cast<std::uint8_t>(q + (r > .5 || (r == .5 && std::fmod(q, 2.) != 0.)));
}

std::uint8_t half_byte(const std::uint8_t *p) {
  const unsigned bits = unsigned(p[0]) | (unsigned(p[1]) << 8);
  const unsigned exponent = (bits >> 10) & 31, mantissa = bits & 1023;
  if ((bits & 0x8000) != 0) return 0;
  if (exponent == 31) return mantissa == 0 ? 255 : 0;
  const double value = exponent == 0 ? std::ldexp(double(mantissa), -24)
                                    : std::ldexp(double(1024 + mantissa), int(exponent) - 25);
  return quantize(255 * std::clamp(value, 0., 1.));
}

int pixel_size(std::int64_t format) {
  switch (format) {
    case 0: case 2: return 1;
    case 1: case 3: return 2;
    case 4: return 3;
    case 5: return 4;
    case 14: return 6;
    case 15: return 8;
    default: return 0;
  }
}

std::array<std::uint8_t, 4> read(const std::uint8_t *p, std::int64_t format) {
  switch (format) {
    case 0: return {p[0], p[0], p[0], 255};
    case 1: return {p[0], p[0], p[0], p[1]};
    case 2: return {p[0], 0, 0, 255};
    case 3: return {p[0], p[1], 0, 255};
    case 4: return {p[0], p[1], p[2], 255};
    case 5: return {p[0], p[1], p[2], p[3]};
    case 14: return {half_byte(p), half_byte(p + 2), half_byte(p + 4), 255};
    case 15: return {half_byte(p), half_byte(p + 2), half_byte(p + 4), half_byte(p + 6)};
    default: return {};
  }
}

}  // namespace

bool texture_preview_format_supported(std::int64_t format) { return pixel_size(format) != 0; }

rs2::PreviewRegion preview_region_key(double x, double y, double w, double h,
                                     std::uint32_t logical_width, std::uint32_t logical_height) {
  if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(w) || !std::isfinite(h) ||
      !std::isfinite(x + w) || !std::isfinite(y + h)) return std::nullopt;
  const double x0 = std::clamp(std::floor(std::min(x, x + w)), 0., double(logical_width));
  const double y0 = std::clamp(std::floor(std::min(y, y + h)), 0., double(logical_height));
  const double x1 = std::clamp(std::ceil(std::max(x, x + w)), 0., double(logical_width));
  const double y1 = std::clamp(std::ceil(std::max(y, y + h)), 0., double(logical_height));
  if (x1 <= x0 || y1 <= y0) return std::nullopt;
  return std::array<std::uint32_t, 4>{static_cast<std::uint32_t>(x0), static_cast<std::uint32_t>(y0),
      static_cast<std::uint32_t>(x1 - x0), static_cast<std::uint32_t>(y1 - y0)};
}

rs2::PreviewRegion preview_physical_region(rs2::PreviewRegion logical, std::uint32_t lw,
    std::uint32_t lh, std::uint32_t pw, std::uint32_t ph) {
  if (!logical || !lw || !lh || !pw || !ph) return std::nullopt;
  const auto &r = *logical;
  auto axis = [](std::uint32_t x, std::uint32_t n, std::uint32_t l, std::uint32_t p) {
    const auto lo = std::min<std::uint64_t>(std::min<std::uint64_t>(x, l) * p / l, p - 1);
    const auto hi = std::clamp<std::uint64_t>((std::min<std::uint64_t>(std::uint64_t(x) + n, l) * p + l - 1) / l, lo + 1, p);
    return std::array<std::uint32_t, 2>{std::uint32_t(lo), std::uint32_t(hi - lo)};
  };
  const auto x = axis(r[0], r[2], lw, pw), y = axis(r[1], r[3], lh, ph);
  return std::array<std::uint32_t, 4>{x[0], y[0], x[1], y[1]};
}

bool texture_preview(const std::uint8_t *pixels, std::size_t bytes, std::int64_t format,
                     std::uint32_t width, std::uint32_t height, std::uint32_t size,
                     rs2::PreviewRegion region, TexturePreview *out) {
  const int stride = pixel_size(format);
  if (out == nullptr || pixels == nullptr || stride == 0 || width == 0 || height == 0 ||
      size == 0 || size > 64 ||
      std::uint64_t(width) * height > std::numeric_limits<std::size_t>::max() / stride ||
      bytes < std::uint64_t(width) * height * stride) return false;
  const auto box = region.value_or(std::array<std::uint32_t, 4>{0, 0, width, height});
  const auto ox = box[0], oy = box[1], w = box[2], h = box[3];
  if (w == 0 || h == 0 || std::uint64_t(ox) + w > width || std::uint64_t(oy) + h > height)
    return false;
  TexturePreview result;
  const auto longest = std::max(w, h);
  const auto cap = std::min(size, longest);
  result.width = dimension(w, cap, longest);
  result.height = dimension(h, cap, longest);
  result.rgba.resize(std::size_t(result.width) * result.height * 4);
  for (std::uint32_t by = 0; by < result.height; ++by) {
    for (std::uint32_t bx = 0; bx < result.width; ++bx) {
      std::uint64_t a = 0, r = 0, g = 0, b = 0;
      const auto x0 = edge(bx, w, result.width), x1 = edge(bx + 1, w, result.width);
      const auto y0 = edge(by, h, result.height), y1 = edge(by + 1, h, result.height);
      for (auto y = y0; y < y1; ++y) {
        for (auto x = x0; x < x1; ++x) {
          const auto p = read(pixels + (std::size_t(y + oy) * width + x + ox) * stride, format);
          a += p[3]; r += std::uint64_t(p[0]) * p[3];
          g += std::uint64_t(p[1]) * p[3]; b += std::uint64_t(p[2]) * p[3];
        }
      }
      auto *p = result.rgba.data() + 4 * (std::size_t(by) * result.width + bx);
      p[0] = a ? quantize(double(r) / a) : 0;
      p[1] = a ? quantize(double(g) / a) : 0;
      p[2] = a ? quantize(double(b) / a) : 0;
      p[3] = quantize(255 * std::sqrt(double(a) / (255. * (x1-x0) * (y1-y0))));
    }
  }
  *out = std::move(result);
  return true;
}

}  // namespace grc::rs

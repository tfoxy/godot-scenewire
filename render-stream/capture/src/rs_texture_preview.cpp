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

// Alpha and alpha-weighted colour, summed over a box.
struct Sums {
  std::uint64_t a = 0, r = 0, g = 0, b = 0;
};

// The longest row whose weighted sums fit 32-bit lanes: each texel adds at most 255 * 255.
constexpr std::uint32_t kLaneTexels = std::numeric_limits<std::uint32_t>::max() / (255u * 255u);

// Adds `N` texels of `Channels` bytes each to 32-bit lanes, as read() maps them but with a missing
// alpha weighing 1 instead of 255.
template <int Channels, std::uint32_t N>
inline void add_texels(const std::uint8_t *p, std::uint32_t *r, std::uint32_t *g, std::uint32_t *b,
                       std::uint32_t *a) {
  std::uint32_t lr = 0, lg = 0, lb = 0, la = 0;
  for (std::uint32_t i = 0; i < N; ++i) {
    std::uint32_t weight = 1;
    if constexpr (Channels == 4) weight = p[i * Channels + 3];
    lr += p[i * Channels] * weight;
    if constexpr (Channels > 1) lg += p[i * Channels + 1] * weight;
    if constexpr (Channels > 2) lb += p[i * Channels + 2] * weight;
    la += weight;
  }
  *r += lr; *g += lg; *b += lb; *a += la;
}

// Adds a row of `n` (<= kLaneTexels) texels. Blocks have a constant length because GCC vectorizes
// at -O2 only loops whose trip count it knows.
template <int Channels>
void add_row(const std::uint8_t *p, std::uint32_t n, Sums *out) {
  constexpr std::uint32_t kBlock = 16;
  std::uint32_t r = 0, g = 0, b = 0, a = 0;
  for (; n >= kBlock; n -= kBlock, p += kBlock * Channels) add_texels<Channels, kBlock>(p, &r, &g, &b, &a);
  for (; n > 0; --n, p += Channels) add_texels<Channels, 1>(p, &r, &g, &b, &a);
  const std::uint64_t scale = Channels == 4 ? 1 : 255;
  out->r += r * scale; out->g += g * scale; out->b += b * scale; out->a += a * scale;
}

using RowReader = void (*)(const std::uint8_t *, std::uint32_t, Sums *);

// The row loop for a byte format, null for one only read() handles.
RowReader row_reader(std::int64_t format) {
  switch (format) {
    case 2: return add_row<1>;
    case 3: return add_row<2>;
    case 4: return add_row<3>;
    case 5: return add_row<4>;
    default: return nullptr;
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

std::uint64_t texture_preview_extent(std::int64_t format, std::uint32_t width, std::uint32_t height,
                                     rs2::PreviewRegion region) {
  const std::uint64_t stride = pixel_size(format);
  if (stride == 0 || width == 0 || height == 0 ||
      std::uint64_t(width) * height > std::numeric_limits<std::uint64_t>::max() / stride) return 0;
  const auto box = region.value_or(std::array<std::uint32_t, 4>{0, 0, width, height});
  const std::uint64_t right = std::uint64_t(box[0]) + box[2], bottom = std::uint64_t(box[1]) + box[3];
  if (box[2] == 0 || box[3] == 0 || right > width || bottom > height) return 0;
  return ((bottom - 1) * width + right) * stride;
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
  const RowReader rows = row_reader(format);
  for (std::uint32_t by = 0; by < result.height; ++by) {
    for (std::uint32_t bx = 0; bx < result.width; ++bx) {
      Sums s;
      const auto x0 = edge(bx, w, result.width), x1 = edge(bx + 1, w, result.width);
      const auto y0 = edge(by, h, result.height), y1 = edge(by + 1, h, result.height);
      const bool fast = rows != nullptr && x1 - x0 <= kLaneTexels;
      for (auto y = y0; y < y1; ++y) {
        const auto *row = pixels + (std::size_t(y + oy) * width + x0 + ox) * stride;
        if (fast) {
          rows(row, x1 - x0, &s);
          continue;
        }
        for (auto x = x0; x < x1; ++x, row += stride) {
          const auto p = read(row, format);
          s.a += p[3]; s.r += std::uint64_t(p[0]) * p[3];
          s.g += std::uint64_t(p[1]) * p[3]; s.b += std::uint64_t(p[2]) * p[3];
        }
      }
      auto *p = result.rgba.data() + 4 * (std::size_t(by) * result.width + bx);
      p[0] = s.a ? quantize(double(s.r) / s.a) : 0;
      p[1] = s.a ? quantize(double(s.g) / s.a) : 0;
      p[2] = s.a ? quantize(double(s.b) / s.a) : 0;
      p[3] = quantize(255 * std::sqrt(double(s.a) / (255. * (x1-x0) * (y1-y0))));
    }
  }
  *out = std::move(result);
  return true;
}

}  // namespace grc::rs

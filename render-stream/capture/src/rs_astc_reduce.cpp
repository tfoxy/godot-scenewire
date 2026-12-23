#include "rs_astc_reduce.h"

#include <utility>

#include "rs_opacity.h"

namespace grc::rs::astc {

namespace {
// GOM1's cell_log2 for a reduced image, the same 4-texel cells as a full-size proof.
constexpr unsigned kCellLog2 = 2;

// Positions are measured in units of 1/to of a source texel along an axis of `from` texels, so a source
// texel is `to` units long, a destination texel `from` units, and every overlap is an integer.
struct Span {
  std::uint32_t at;      // the first destination texel this source texel falls in
  std::uint32_t first;   // units in it
  std::uint32_t second;  // units in the next one
};

std::vector<Span> spans(std::uint32_t from, std::uint32_t to) {
  std::vector<Span> out(from);
  for (std::uint32_t i = 0; i < from; ++i) {
    const std::uint64_t begin = std::uint64_t{i} * to;
    const std::uint64_t at = begin / from;
    const auto first = static_cast<std::uint32_t>(std::min<std::uint64_t>(to, (at + 1) * from - begin));
    out[i] = {static_cast<std::uint32_t>(at), first, to - first};
  }
  return out;
}

std::uint8_t rounded(std::uint64_t sum, std::uint64_t weight) {
  return static_cast<std::uint8_t>((2 * sum + weight) / (2 * weight));
}
}  // namespace

bool area_average(const std::uint8_t *rgba, Size from, Size to, PageBytes *out) {
  if (rgba == nullptr || to.width == 0 || to.height == 0 || to.width > from.width ||
      to.height > from.height || from.width > kMaxAverageSide || from.height > kMaxAverageSide) {
    return false;
  }
  const std::size_t stride = std::size_t{from.width} * 4;
  const std::size_t row_sums = std::size_t{to.width} * 4;
  const auto columns = spans(from.width, to.width);
  const auto rows = spans(from.height, to.height);
  out->resize(row_sums * to.height);
  // Per destination texel: colour times alpha for each colour, then alpha.
  std::vector<std::uint32_t> line(row_sums);
  std::vector<std::uint64_t> sums(row_sums), next(row_sums);
  const std::uint64_t area = std::uint64_t{from.width} * from.height;

  // Where nothing has alpha the weighted sums are empty, so the colour is averaged from the source.
  const auto plain_colour = [&](std::uint32_t dx, std::uint32_t dy, std::uint8_t *texel) {
    std::uint64_t sum[3] = {};
    const std::uint64_t x0 = std::uint64_t{dx} * from.width, x1 = x0 + from.width;
    const std::uint64_t y0 = std::uint64_t{dy} * from.height, y1 = y0 + from.height;
    for (std::uint64_t y = y0 / to.height; y * to.height < y1; ++y) {
      const auto high = std::min(y1, (y + 1) * to.height) - std::max(y0, y * to.height);
      for (std::uint64_t x = x0 / to.width; x * to.width < x1; ++x) {
        const auto weight = high * (std::min(x1, (x + 1) * to.width) - std::max(x0, x * to.width));
        const std::uint8_t *p = rgba + y * stride + x * 4;
        for (int c = 0; c < 3; ++c) sum[c] += weight * p[c];
      }
    }
    for (int c = 0; c < 3; ++c) texel[c] = rounded(sum[c], area);
  };
  const auto finish_row = [&](std::uint32_t dy) {
    std::uint8_t *texel = out->data() + dy * row_sums;
    for (std::uint32_t dx = 0; dx < to.width; ++dx, texel += 4) {
      const std::uint64_t *sum = &sums[std::size_t{dx} * 4];
      texel[3] = rounded(sum[3], area);
      if (sum[3] == 0) {
        plain_colour(dx, dy, texel);
      } else {
        for (int c = 0; c < 3; ++c) texel[c] = rounded(sum[c], sum[3]);
      }
    }
  };

  for (std::uint32_t y = 0; y < from.height; ++y) {
    std::fill(line.begin(), line.end(), 0);
    const std::uint8_t *p = rgba + y * stride;
    for (std::uint32_t x = 0; x < from.width; ++x, p += 4) {
      const Span &span = columns[x];
      const std::uint32_t a = p[3];
      if (a == 0) continue;
      const std::uint32_t value[4] = {p[0] * a, p[1] * a, p[2] * a, a};
      std::uint32_t *to_sum = &line[std::size_t{span.at} * 4];
      for (int c = 0; c < 4; ++c) to_sum[c] += span.first * value[c];
      if (span.second != 0) {
        for (int c = 0; c < 4; ++c) to_sum[4 + c] += span.second * value[c];
      }
    }
    const Span &span = rows[y];
    for (std::size_t i = 0; i < row_sums; ++i) sums[i] += std::uint64_t{span.first} * line[i];
    if (span.second != 0) {
      for (std::size_t i = 0; i < row_sums; ++i) next[i] = std::uint64_t{span.second} * line[i];
    }
    if (y + 1 == from.height || rows[y + 1].at != span.at) {
      finish_row(span.at);
      std::swap(sums, next);
      std::fill(next.begin(), next.end(), 0);
    }
  }
  return true;
}

bool reduced_levels(const std::uint8_t *rgba, Size from, bool mipmaps, std::vector<PageBytes> *levels) {
  levels->clear();
  Size size = reduced_size(from.width, from.height);
  PageBytes level;
  if (!area_average(rgba, from, size, &level)) return false;
  levels->push_back(std::move(level));
  while (mipmaps && (size.width > 1 || size.height > 1)) {
    const Size half{std::max<std::uint32_t>(1, size.width >> 1), std::max<std::uint32_t>(1, size.height >> 1)};
    if (!area_average(levels->back().data(), size, half, &level)) return false;
    levels->push_back(std::move(level));
    size = half;
  }
  return true;
}

PageBytes reduced_opacity(const PageBytes &alpha, Size reduced, Size full) {
  if (reduced.width == 0 || reduced.height == 0 || reduced.width > full.width ||
      reduced.height > full.height || alpha.size() != std::size_t{reduced.width} * reduced.height) {
    return {};
  }
  // The reduced texels a cell of the texture depends on along one axis.
  struct Range {
    std::uint32_t begin, end;
  };
  constexpr std::uint32_t edge = 1u << kCellLog2;
  const auto ranges = [](std::uint32_t whole, std::uint32_t small) {
    std::vector<Range> out;
    for (std::uint64_t at = 0; at < whole; at += edge) {
      const std::uint64_t end = std::min<std::uint64_t>(at + edge, whole);
      const std::uint64_t first = at * small / whole;
      const std::uint64_t last = (end * small + whole - 1) / whole + 1;
      out.push_back({static_cast<std::uint32_t>(first == 0 ? 0 : first - 1),
                     static_cast<std::uint32_t>(std::min<std::uint64_t>(last, small))});
    }
    return out;
  };
  const auto columns = ranges(full.width, reduced.width);
  const auto rows = ranges(full.height, reduced.height);
  PageBytes cells(columns.size() * rows.size());
  std::vector<std::uint8_t> band(reduced.width);
  auto *cell = cells.data();
  for (const Range &row : rows) {
    std::fill(band.begin(), band.end(), kCellOpaque | kCellClear);
    for (std::uint32_t y = row.begin; y < row.end; ++y) {
      const std::uint8_t *a = alpha.data() + std::size_t{y} * reduced.width;
      for (std::uint32_t x = 0; x < reduced.width; ++x) {
        band[x] &= a[x] == 255 ? kCellOpaque : a[x] == 0 ? kCellClear : 0;
      }
    }
    for (const Range &column : columns) {
      std::uint8_t proven = kCellOpaque | kCellClear;
      for (std::uint32_t x = column.begin; x < column.end; ++x) proven &= band[x];
      *cell++ = proven;
    }
  }
  return encode_opacity_cells<PageBytes>(full.width, full.height, kCellLog2, cells.data(), cells.size());
}

}  // namespace grc::rs::astc

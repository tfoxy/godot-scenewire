// Compute the rounding grids from this publication's skinned points and transforms.
// All math through the final float assignment uses double precision.
#pragma once

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string_view>
#include <vector>

namespace grc::rs::skeleton {

struct Grids {
  int position = 0;
  int turn = 0;
};

inline constexpr Grids kDefaultGrids{16, 4096};

inline bool parse(const char *env_value, Grids *out) {
  if (!env_value) {
    *out = kDefaultGrids;
    return true;
  }
  const std::string_view text(env_value);
  *out = {};
  if (text == "off") return true;
  const auto comma = text.find(',');
  if (comma == text.npos) return false;
  const auto grid = [](std::string_view value, int limit, int *n) {
    const auto end = value.data() + value.size();
    auto result = std::from_chars(value.data(), end, *n);
    return result.ec == std::errc{} && result.ptr == end &&
           *n > 0 && *n <= limit && (*n & (*n - 1)) == 0;
  };
  return grid(text.substr(0, comma), 4096, &out->position) &&
         grid(text.substr(comma + 1), 1 << 20, &out->turn);
}

struct Point {
  double x, y;
};

struct Box {
  static constexpr double inf = std::numeric_limits<double>::infinity();
  Point lo{inf, inf}, hi{-inf, -inf};
  bool known = true;
  void add(Point p) {
    if (!std::isfinite(p.x) || !std::isfinite(p.y)) known = false;
    lo = {std::min(lo.x, p.x), std::min(lo.y, p.y)};
    hi = {std::max(hi.x, p.x), std::max(hi.y, p.y)};
  }
};

struct Transform {
  double a, b, c, d, x, y;
  explicit Transform(const float *p) : a(p[0]), b(p[1]), c(p[2]), d(p[3]), x(p[4]), y(p[5]) {}
  Transform(double a0, double b0, double c0, double d0, double x0, double y0)
      : a(a0), b(b0), c(c0), d(d0), x(x0), y(y0) {}
  Point apply(Point p) const { return {a * p.x + c * p.y + x, b * p.x + d * p.y + y}; }
  Transform operator*(const Transform &r) const {
    const auto t = apply({r.x, r.y});
    return {a*r.a + c*r.b, b*r.a + d*r.b, a*r.c + c*r.d, b*r.c + d*r.d, t.x, t.y};
  }
  double det() const { return a*d - b*c; }
  Transform inverse() const {
    const double k = det();
    return {d/k, -b/k, -c/k, a/k, (c*y - d*x)/k, (b*x - a*y)/k};
  }
  double stretch() const {
    return (std::hypot(a+d, b-c) + std::hypot(a-d, b+c)) / 2;
  }
};

struct Bounds {
  Box box;
  double stretch = 0;

  void include(const Box &points, Transform base, Transform item, Transform canvas, Transform draw) {
    if (!points.known || !base.det() || !item.det()) {
      box.known = false;
      return;
    }
    const auto m = base.inverse() * item;
    for (double x : {points.lo.x, points.hi.x})
      for (double y : {points.lo.y, points.hi.y}) box.add(m.apply({x,y}));
    const double s = (canvas * item * draw * item.inverse() * base).stretch();
    if (!std::isfinite(s)) box.known = false;
    stretch = std::max(stretch, s);
  }

  Grids round_pose(Grids grid, const std::vector<float> &exact, std::vector<float> *pose) const {
    *pose = exact;
    if (!grid.position || !box.known || box.lo.x > box.hi.x) return {};
    const double radius = std::hypot(box.hi.x - box.lo.x, box.hi.y - box.lo.y) / 2 + 1;
    while (stretch * radius / grid.turn > 1.0 / 16) {
      if (grid.turn >= (1 << 20)) return {};
      grid.turn *= 2;
    }
    while (stretch * 0.7072 / grid.position > 1.0 / 16) {
      if (grid.position >= 4096) return {};
      grid.position *= 2;
    }
    const double cx = std::round((box.hi.x + box.lo.x) / 2);
    const double cy = std::round((box.hi.y + box.lo.y) / 2);
    const auto nearest = [](double n, int units) { return std::round(n * units) / units; };
    for (std::size_t i = 6; i < pose->size(); i += 6) {
      float *f = pose->data() + i;
      for (int k = 0; k < 2; ++k) {
        const double a = nearest(f[k], grid.turn);
        const double b = nearest(f[k+2], grid.turn);
        const double t = f[k+4] + (f[k] - a) * cx + (f[k+2] - b) * cy;
        f[k] = static_cast<float>(a);
        f[k+2] = static_cast<float>(b);
        f[k+4] = static_cast<float>(nearest(t, grid.position));
      }
      // At large offsets a float's spacing can exceed the chosen position grid.
      // The norm of this affine error is convex, so its corner maximum covers the box.
      const float *src = exact.data() + i;
      const Transform delta(double(f[0]) - src[0], double(f[1]) - src[1],
                            double(f[2]) - src[2], double(f[3]) - src[3],
                            double(f[4]) - src[4], double(f[5]) - src[5]);
      for (double x : {box.lo.x, box.hi.x}) {
        for (double y : {box.lo.y, box.hi.y}) {
          const auto error = delta.apply({x, y});
          const double distance = std::hypot(error.x, error.y) * stretch * (1.0 + 4.0 / 65535);
          if (!std::isfinite(distance) || distance > 0.125) {
            *pose = exact;
            return {};
          }
        }
      }
    }
    return grid;
  }
};

}  // namespace grc::rs::skeleton

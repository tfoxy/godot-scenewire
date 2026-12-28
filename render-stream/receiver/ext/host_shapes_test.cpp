#include "host_shapes.h"

#include <cassert>
#include <cstdio>

namespace {
// What Godot 4.7 and later draw for the width they are given (renderer_canvas_cull.cpp).
float engine_line(float w) {
  const float feather = 1.25f;
  const double epsilon = 0.00001;  // CMP_EPSILON
  if (w <= 0.0f) return w;
  if (w <= feather * 2.0f + epsilon) return w * 0.5f;
  if (w <= feather * 4.0f + epsilon) {
    float t = (w - feather * 2.0f) / (feather * 2.0f);
    return w * 0.5f + t * ((w - feather * 0.5f) - w * 0.5f);
  }
  return w - feather * 0.5f;
}
}  // namespace

int main() {
  HostShapes same;
  same.set_engine(4, 6);
  float untouched[4] = {1, 2, 3, 4};
  same.rect(untouched);
  unsigned char aa = 1;
  assert(same.line_width(3.0) == 3.0 && untouched[0] == 1 && untouched[3] == 4);
  assert(same.circle_radius(-5.0, &aa) == -5.0 && aa == 1);

  HostShapes host;
  host.set_engine(4, 7);
  assert(host.engine_insets);
  for (double w = 0.01; w < 40.0; w += 0.01) {
    double drawn = engine_line(float(host.line_width(w)));
    if (std::fabs(drawn - w) > 1e-5 * (1.0 + w)) {
      std::printf("line width %f is drawn as %f\n", w, drawn);
      return 1;
    }
  }
  assert(host.line_width(-1.0) == -1.0 && host.line_width(0.0) == 0.0);  // Thin lines have no feather.

  float rect[4] = {10, 20, 30, 0.5f};
  host.rect(rect);  // The engine then grows it by -0.3125.
  assert(rect[0] + 0.3125f == 10 && rect[1] + 0.3125f == 20 && rect[2] - 0.625f == 30 && rect[3] - 0.625f == 0.5f);
  assert(host.circle_radius(16.0, &aa) - 0.3125 == 16.0 && aa == 1);
  assert(host.circle_radius(-16.0, &aa) == -16.0 && aa == 0);
  HostShapes next;
  next.set_engine(5, 0);
  assert(next.engine_insets);
  std::puts("host shapes: ok");
  return 0;
}

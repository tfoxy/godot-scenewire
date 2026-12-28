// The sizes that make this engine draw an antialiased shape as the host's Godot 4.5 does.
//
// An antialiased line, rectangle or circle is a solid shape with a feather around it. From Godot 4.7 on the
// engine makes the solid part smaller, to make up for the feather (RendererCanvasCull:
// canvas_item_get_compensated_antialiasing_width, canvas_item_add_rect, canvas_item_add_ellipse). The host's
// engine does not, so the receiver passes sizes that the engine turns back into the recorded ones.
//
// The result is the recorded size to within 0.000002 px for widths up to 40, not always the same bits: the
// engine has no input that gives a width of exactly 2, 3 or 4.
#pragma once

#include <cmath>

struct HostShapes {
  static constexpr double kFeather = 1.25;           // FEATHER_SIZE
  static constexpr double kInset = kFeather * 0.25;  // per side of a rectangle, and of a circle's radius

  bool engine_insets = false;

  void set_engine(unsigned major, unsigned minor) {
    engine_insets = major > 4 || (major == 4 && minor >= 7);
  }

  double line_width(double width) const {
    if (!engine_insets || !(width > 0.0)) return width;
    if (width <= kFeather) return width * 2.0;
    if (width >= kFeather * 3.5) return width + kFeather * 0.5;
    // Between widths of 2 and 4 feathers the engine blends "half" into "half a feather less". With the
    // feather's value, it draws w as 0.2 w^2 - 0.25 w + 0.625. This is the root in that range.
    return (0.25 + std::sqrt(0.0625 - 0.8 * (0.625 - width))) / 0.4;
  }

  // rect: x, y, width, height
  void rect(float *rect) const {
    if (!engine_insets) return;
    rect[0] -= float(kInset);
    rect[1] -= float(kInset);
    rect[2] += float(kInset * 2.0);
    rect[3] += float(kInset * 2.0);
  }

  // The engine clamps a negative radius to nothing once it is antialiased. The host draws the mirrored
  // circle with its feather inside, which is what the circle without a feather looks like.
  double circle_radius(double radius, unsigned char *antialiased) const {
    if (!engine_insets) return radius;
    if (radius < 0.0) {
      *antialiased = 0;
      return radius;
    }
    return radius + kInset;
  }
};

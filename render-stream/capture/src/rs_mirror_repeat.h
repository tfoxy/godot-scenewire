// The copies of a repeated layer as draw commands (render-stream.md "Draw commands").
//
// The engine draws an item below a repeating one (canvas_set_item_repeat, canvas_set_item_mirroring)
// once per copy, adding the copy's offset, turned by the source's basis, to the item's origin. The
// mirror publishes the same picture as one longer list: for each copy, add_set_transform with the
// move, then the item's commands. Pure functions; the mirror owns the state.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "rs2_snapshot_canvas.h"

namespace grc::rs::repeat {

// One item's own repeat. A size of zero or no times is none, and the item inherits.
struct Own {
  float x = 0.0f;
  float y = 0.0f;
  std::int32_t times = 0;
  bool operator==(const Own &) const = default;
  bool active() const { return times > 0 && (x != 0.0f || y != 0.0f); }
};

// The 2x2 basis {x.x, x.y, y.x, y.y} of the transforms strictly below the source, through the item.
using Basis = std::array<float, 4>;
inline constexpr Basis kIdentityBasis = {1.0f, 0.0f, 0.0f, 1.0f};

inline Basis basis_of(const rs2::Xform &x) { return {x[0], x[1], x[2], x[3]}; }

// outer * inner.
inline Basis compose(const Basis &o, const Basis &i) {
  return {o[0] * i[0] + o[2] * i[1], o[1] * i[0] + o[3] * i[1], o[0] * i[2] + o[2] * i[3],
          o[1] * i[2] + o[3] * i[3]};
}

// What decides an item's copies, besides its commands.
struct Plan {
  Own own;                        // the source's; inactive: the item is not repeated
  Basis basis = kIdentityBasis;   // below the source
  bool refused = false;           // a canvas group, a back-buffer copy or the identity transform
  bool draws_empty = false;       // draws with no commands: a canvas group or a back-buffer copy
  bool mirroring = false;         // the source's call, for the canvas-repeat entry's op
  bool operator==(const Plan &) const = default;
};

inline bool invertible(const Basis &r) {
  const float det = r[0] * r[3] - r[1] * r[2];
  return det != 0.0f && std::isfinite(1.0f / det);
}

// inverse(basis) * (ox, oy): the copy's move in the item's space. + 0.0f: no negative zero.
inline rs2::Point2 move_of(const Basis &r, float ox, float oy) {
  const float det = r[0] * r[3] - r[1] * r[2];
  return {(r[3] * ox - r[2] * oy) / det + 0.0f, (r[0] * oy - r[1] * ox) / det + 0.0f};
}

// The engine's copies (rasterizer_canvas_gles3.cpp): from size * -(times / 2), rows of y, in each x.
struct Grid {
  float start_x, start_y;
  std::int64_t nx, ny;  // steps along each axis (0: that axis does not repeat)
};

inline Grid grid_of(const Own &own) {
  const float half = static_cast<float>(own.times / 2);
  return {own.x * -half, own.y * -half, own.x != 0.0f ? own.times : 0,
          own.y != 0.0f ? own.times : 0};
}

enum class Widened : std::uint8_t {
  Widened,    // `out` holds the copies
  Unchanged,  // publish the recorded list: not repeated, nothing to copy, or a singular basis
  Refused,    // publish the recorded list and record canvas-repeat
};

// The inline data (points, colours, UVs, indices) one widened list may hold. The command limit
// alone lets a few large polygons pass the message limit, which ends the connection.
inline constexpr std::size_t kMaxWidenedDataBytes = 1u << 20;

// The published list of `in` under `plan`, at most `max_commands` long and holding at most
// kMaxWidenedDataBytes of inline data.
inline Widened widen(const std::vector<rs2::Command> &in, const Plan &plan,
                     std::size_t max_commands, std::vector<rs2::Command> *out) {
  if (!plan.own.active()) {
    return Widened::Unchanged;
  }
  if (plan.refused && (!in.empty() || plan.draws_empty)) {
    return Widened::Refused;
  }
  if (in.empty() || !invertible(plan.basis)) {
    return Widened::Unchanged;
  }
  // The engine ends an item's commands with clip_ignore still on by dropping the clip, so every
  // later copy is unclipped from its first command and its own add_clip_ignore calls change nothing.
  std::size_t clips = 0;
  std::size_t data = 0;  // one copy's inline data, as it is encoded
  bool ignoring = false;
  for (const rs2::Command &command : in) {
    data += 8 * command.points.size() + 16 * command.colors.size() + 8 * command.uvs.size() +
            4 * command.indices.size();
    if (command.kind == rs2::CommandKind::AddClipIgnore) {
      ++clips;
      ignoring = command.clip_ignore;
    }
  }
  const Grid grid = grid_of(plan.own);
  // At most 2^31 each, so the product fits.
  const std::uint64_t copies = static_cast<std::uint64_t>(grid.nx + 1) *
                               static_cast<std::uint64_t>(grid.ny + 1);
  const std::size_t first = in.size() + 1;
  const std::size_t later = first - (ignoring ? clips : 0);
  if (first > max_commands || copies - 1 > (max_commands - first) / later ||
      data > kMaxWidenedDataBytes / copies) {
    return Widened::Refused;
  }
  out->clear();
  out->reserve(first + static_cast<std::size_t>(copies - 1) * later);
  bool again = false;
  for (std::int64_t ry = 0; ry <= grid.ny; ++ry) {
    const float oy = grid.start_y + static_cast<float>(ry) * plan.own.y;
    for (std::int64_t rx = 0; rx <= grid.nx; ++rx) {
      const float ox = grid.start_x + static_cast<float>(rx) * plan.own.x;
      const rs2::Point2 move = move_of(plan.basis, ox, oy);
      // Each copy starts from an untouched transform: this is the reset.
      rs2::Command &lead = out->emplace_back();
      lead.kind = rs2::CommandKind::AddSetTransform;
      lead.transform = {1.0f, 0.0f, 0.0f, 1.0f, move[0], move[1]};
      for (const rs2::Command &command : in) {
        if (again && ignoring && command.kind == rs2::CommandKind::AddClipIgnore) {
          continue;
        }
        out->push_back(command);
        if (command.kind == rs2::CommandKind::AddSetTransform) {
          out->back().transform[4] += move[0];
          out->back().transform[5] += move[1];
        }
      }
      again = true;
    }
  }
  return Widened::Widened;
}

// `rect` (x, y, width, height) grown over every copy of it. The moves are linear in the offsets, so
// the four corner copies bound them all.
inline rs2::Rect4 cover(const rs2::Rect4 &rect, const Plan &plan) {
  if (!plan.own.active() || plan.refused || !invertible(plan.basis)) {
    return rect;
  }
  const Grid grid = grid_of(plan.own);
  const float end_x = grid.start_x + static_cast<float>(grid.nx) * plan.own.x;
  const float end_y = grid.start_y + static_cast<float>(grid.ny) * plan.own.y;
  float lo_x = 0.0f, hi_x = 0.0f, lo_y = 0.0f, hi_y = 0.0f;  // the zero copy is one of them
  for (const float ox : {grid.start_x, end_x}) {
    for (const float oy : {grid.start_y, end_y}) {
      const rs2::Point2 move = move_of(plan.basis, ox, oy);
      lo_x = std::min(lo_x, move[0]);
      hi_x = std::max(hi_x, move[0]);
      lo_y = std::min(lo_y, move[1]);
      hi_y = std::max(hi_y, move[1]);
    }
  }
  const float x0 = std::min(rect[0], rect[0] + rect[2]) + lo_x;
  const float y0 = std::min(rect[1], rect[1] + rect[3]) + lo_y;
  const float x1 = std::max(rect[0], rect[0] + rect[2]) + hi_x;
  const float y1 = std::max(rect[1], rect[1] + rect[3]) + hi_y;
  return {x0, y0, x1 - x0, y1 - y0};
}

}  // namespace grc::rs::repeat

// Canvas and item state, draw commands and their wire values.
#ifndef GRC_RS2_SNAPSHOT_CANVAS_H
#define GRC_RS2_SNAPSHOT_CANVAS_H

#include "rs2_snapshot_material.h"
#include "rs2_snapshot_storage.h"
#include "rs2_snapshot_wire.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace grc {
namespace rs2 {

// Floats per entry in the canvas, item and draw command blocks.

inline constexpr std::size_t kItemFloats = 18;    // xform 6, modulate 4, self_modulate 4, custom rect 4
inline constexpr std::size_t kCanvasFloats = 6;   // xform 6
inline constexpr std::size_t kAddRectFloats = 8;              // rect 4, colour 4
inline constexpr std::size_t kAddTextureRectFloats = 8;       // rect 4, modulate 4
inline constexpr std::size_t kAddTextureRectRegionFloats = 12;  // rect 4, src 4, modulate 4
// new at /3: rect 4, src 4, modulate 4, px_range 1, scale 1 (render-stream.md "Draw commands").
inline constexpr std::size_t kAddMsdfTextureRectRegionFloats = 14;
// new at /4 (render-stream.md "Draw commands"): fixed float counts; the variable-length ops
// (AddPolyline/AddMultiline/AddPrimitive/AddPolygon/AddTriangleArray) are computed from their
// points/colors/uvs vectors instead.
inline constexpr std::size_t kAddLineFloats = 9;        // from 2, to 2, colour 4, width 1
inline constexpr std::size_t kAddCircleFloats = 7;       // position 2, radius 1, colour 4
inline constexpr std::size_t kAddNinePatchFloats = 16;   // rect 4, source 4, margins 2+2, modulate 4
inline constexpr std::size_t kAddMeshFloats = 10;        // transform 6, modulate 4
inline constexpr std::size_t kAddSetTransformFloats = 6;  // transform 6

inline constexpr std::size_t kMaxLiveItems = 4096;
inline constexpr std::size_t kMaxCommandsPerItem = 1024;

enum class CanvasRole : std::uint8_t { None, Root };  // None -> JSON null

enum class ParentKind : std::uint8_t { None, Canvas, Item };  // None -> JSON null
inline const char *to_wire(ParentKind v) {
  return v == ParentKind::Canvas ? "canvas" : "item";  // None is encoded as null, never spelled
}

// AddMsdfTextureRectRegion: new at /3 (render-stream.md "Draw commands"). AddLine..AddClipIgnore: new
// at /4 (render-stream.md "Draw commands").
enum class CommandKind : std::uint8_t {
  AddRect,
  AddTextureRect,
  AddTextureRectRegion,
  AddMsdfTextureRectRegion,
  AddLine,
  AddPolyline,
  AddMultiline,
  AddCircle,
  AddPrimitive,
  AddPolygon,
  AddTriangleArray,
  AddNinePatch,
  AddMesh,
  AddSetTransform,
  AddClipIgnore,
  Unsupported,
  AddMultimesh,  // new at /11 (PM1)
  AddParticles,  // new at /12 (PM5, render-stream.md "Particles")
};

// CanvasTextureHeadless (G2d): a texture draw naming RID() on a headless host, whose dummy
// storage's canvas_texture_allocate() returns RID() (render-stream.md "Draw commands").
// UnknownMesh/SkinnedGeometry: new at /4 (render-stream.md "Draw commands"; D16).
enum class UnsupportedCmdReason : std::uint8_t {
  UnsupportedOp,
  UnknownTexture,
  CanvasTextureHeadless,
  UnknownMesh,
  SkinnedGeometry,
  UnknownMultimesh,  // new at /11 (PM1 rule 7): an add_multimesh naming a RID never seen created
  UnknownParticles,  // new at /12 (PM5): an add_particles naming a RID never seen created
};
inline const char *to_wire(UnsupportedCmdReason v) {
  switch (v) {
  case UnsupportedCmdReason::UnsupportedOp: return "unsupported-op";
  case UnsupportedCmdReason::UnknownTexture: return "unknown-texture";
  case UnsupportedCmdReason::CanvasTextureHeadless: return "canvas-texture-headless";
  case UnsupportedCmdReason::UnknownMesh: return "unknown-mesh";
  case UnsupportedCmdReason::SkinnedGeometry: return "skinned-geometry";
  case UnsupportedCmdReason::UnknownMultimesh: return "unknown-multimesh";
  case UnsupportedCmdReason::UnknownParticles: return "unknown-particles";
  }
  return "unsupported-op";
}

enum class AxisStretchMode : std::uint8_t { Stretch, Tile, TileFit };
inline const char *to_wire(AxisStretchMode v) {
  switch (v) {
  case AxisStretchMode::Stretch: return "stretch";
  case AxisStretchMode::Tile: return "tile";
  case AxisStretchMode::TileFit: return "tile_fit";
  }
  return "stretch";
}

struct ParentRef {
  ParentKind kind = ParentKind::None;
  std::uint32_t id = 0;
};

using Point2 = std::array<float, 2>;
inline constexpr Point2 kZeroPoint2 = {0.0f, 0.0f};

// The command kind determines which fields are meaningful (render-stream.md "Draw commands").
//   AddRect                   antialiased, rect, color
//   AddTextureRect            tex, tile, transpose, rect, modulate
//   AddTextureRectRegion      tex, transpose, clip_uv, rect, src, modulate
//   AddMsdfTextureRectRegion  tex, msdf_outline, rect, src, modulate, msdf_px_range, msdf_scale
//   AddLine                   antialiased, line_from, line_to, color, width
//   AddPolyline               antialiased, width, points, colors (hold-last)
//   AddMultiline              antialiased, width, points, colors (hold-last)
//   AddCircle                 antialiased, circle_position, circle_radius, color
//   AddPrimitive              has_tex/tex, points, colors, uvs
//   AddPolygon                has_tex/tex, points, colors, uvs
//   AddTriangleArray          has_tex/tex, points, colors, uvs, indices, triangle_count
//   AddNinePatch              has_tex/tex, rect, src (source), np_margin_tl, np_margin_br,
//                             x_axis, y_axis, draw_center, modulate
//   AddMesh                   mesh, has_tex/tex, transform, modulate
//   AddSetTransform           transform
//   AddClipIgnore             clip_ignore
//   Unsupported               name, reason
struct Command {
  CommandKind kind = CommandKind::AddRect;
  bool antialiased = false;
  bool has_tex = false;  // false -> "tex": null (the engine's RID())
  std::uint32_t tex = 0;
  bool tile = false;
  bool transpose = false;
  bool clip_uv = false;
  Rect4 rect = kZeroRect;
  Rect4 src = kZeroRect;
  Color4 color = kWhite;     // AddRect, AddLine, AddCircle
  Color4 modulate = kWhite;  // AddTextureRect* / AddMsdf / AddNinePatch / AddMesh
  std::string name;          // Unsupported: the hooked RenderingServer method name
  UnsupportedCmdReason unsupported_reason = UnsupportedCmdReason::UnsupportedOp;
  // new at /3 (AddMsdfTextureRectRegion only): the engine's int outline_size, px_range and
  // size/msdf_size scale (render-stream.md "Draw commands").
  std::int32_t msdf_outline = 0;
  float msdf_px_range = 0.0f;
  float msdf_scale = 0.0f;

  // --- new at /4 (render-stream.md "Draw commands") ------------------------------------------------
  Point2 line_from = kZeroPoint2;   // AddLine
  Point2 line_to = kZeroPoint2;     // AddLine
  float width = 0.0f;               // AddLine, AddPolyline, AddMultiline
  std::vector<Point2> points;       // AddPolyline/AddMultiline/AddPrimitive/AddPolygon/AddTriangleArray
  std::vector<Color4> colors;       // same ops: 0, 1 or n entries (hold-last for poly/multiline)
  std::vector<Point2> uvs;          // AddPrimitive/AddPolygon/AddTriangleArray: 0 or n entries
  std::vector<std::int32_t> indices;  // AddTriangleArray
  std::int32_t triangle_count = -1;   // AddTriangleArray "count" (-1 = all indices)
  Point2 circle_position = kZeroPoint2;  // AddCircle
  float circle_radius = 0.0f;            // AddCircle
  Point2 np_margin_tl = kZeroPoint2;      // AddNinePatch: margin top-left
  Point2 np_margin_br = kZeroPoint2;      // AddNinePatch: margin bottom-right
  AxisStretchMode x_axis = AxisStretchMode::Stretch;  // AddNinePatch
  AxisStretchMode y_axis = AxisStretchMode::Stretch;  // AddNinePatch
  bool draw_center = true;                // AddNinePatch
  std::uint32_t mesh = 0;                 // AddMesh: the wire mesh id (always present for this kind)
  Xform transform = kIdentityXform;       // AddMesh, AddSetTransform
  bool clip_ignore = false;               // AddClipIgnore
  std::uint32_t multimesh = 0;            // AddMultimesh (/11, PM1): the wire multimesh id
  std::uint32_t particles = 0;            // AddParticles (/12, PM5): the wire particles id
};

// render-stream.md "Canvases and items": canvas_item_set_canvas_group_mode's state. Disabled is the RS's
// CANVAS_GROUP_MODE_DISABLED (0) and encodes as null; the engine frees the state then, so a disabled
// group keeps none of the other arguments (they stay at these defaults). ClipOnly, ClipAndDraw and
// Transparent are RS's CanvasGroupMode 1, 2, 3 ("clip_only", "clip_and_draw", "transparent").
enum class CanvasGroupMode : std::uint8_t { Disabled, ClipOnly, ClipAndDraw, Transparent };

// Disabled has no spelling (it encodes as null); the codec never asks for it.
inline const char *to_wire(CanvasGroupMode v) {
  switch (v) {
  case CanvasGroupMode::ClipOnly: return "clip_only";
  case CanvasGroupMode::ClipAndDraw: return "clip_and_draw";
  case CanvasGroupMode::Transparent: return "transparent";
  case CanvasGroupMode::Disabled: break;
  }
  return "disabled";
}

struct CanvasGroupState {
  CanvasGroupMode mode = CanvasGroupMode::Disabled;
  float clear_margin = 0.0f;  // backbuffer_f32[f]
  bool fit_empty = false;
  float fit_margin = 0.0f;  // backbuffer_f32[f + 1]
  bool blur_mipmaps = false;
};

// render-stream.md "Transaction blocks": floats per non-null object in backbuffer_f32.
inline constexpr std::size_t kCanvasGroupFloats = 2;      // clear_margin, fit_margin
inline constexpr std::size_t kCopyToBackbufferFloats = 4;  // rect x, y, w, h

// The mirror's full state for one item at one frame: always carries its complete `commands`.
// Never encoded directly -- see ItemEntry for the wire-level, possibly-null-commands form.
struct ItemState {
  std::uint32_t id = 0;
  Origin origin = Origin::Created;
  ParentRef parent;
  std::vector<std::uint32_t> children;
  Xform xform = kIdentityXform;
  Color4 modulate = kWhite;
  Color4 self_modulate = kWhite;
  bool visible = true;
  std::int32_t draw_index = 0;
  std::int32_t z_index = 0;
  bool z_relative = true;
  bool behind = false;
  bool clip = false;
  bool custom_rect = false;
  Rect4 custom_rect_rect = kZeroRect;
  std::uint32_t visibility_layer = 0xFFFFFFFFu;
  Filter texture_filter = Filter::Default;   // new at /2
  Repeat texture_repeat = Repeat::Default;   // new at /2
  std::uint64_t content_version = 0;
  // shared between the mirror, every snapshot and every base a
  // connection holds until the item records again; an identical /11 re-record keeps the old one.
  SharedVector<Command> commands;
  // --- new at /5 (render-stream.md "Canvases and items"): before content_version on the wire --------------
  bool has_material = false;  // false -> "material": null
  std::uint32_t material = 0;
  bool use_parent_material = false;
  std::uint32_t light_mask = 1; // canvas2d version 3, omitted at the engine default
  std::vector<Param> instance_params;  // sorted by name (byte order; As built)
  // --- new at /10 (render-stream.md "Canvases and items"): after instance_params, before content_version.
  // Item state, never content_version; kept by canvas_item_clear. Encoded at /10 only.
  CanvasGroupState canvas_group;            // mode Disabled -> "canvas_group": null
  bool copy_to_backbuffer = false;          // false -> "copy_to_backbuffer": null
  Rect4 copy_to_backbuffer_rect = kZeroRect;  // as the engine received it (Rect2() = whole target)
  // --- UIT: canvas_item_set_use_identity_transform. Item
  // state, never content_version; kept by canvas_item_clear. Encoded at /11 only, and only when
  // true ("use_identity_transform": true after copy_to_backbuffer; absent when false).
  bool use_identity_transform = false;
  std::uint32_t skeleton = 0;  // canvas2d version 2, omitted when zero
};

struct CanvasState {
  std::uint32_t id = 0;
  Origin origin = Origin::Created;
  CanvasRole role = CanvasRole::None;
  bool attached = false;
  // new at /6 (render-stream.md "Canvases and items"): RS defaults 0, 0; reset to (0,0) on attach
  std::int32_t layer = 0;
  std::int32_t sublayer = 0;
  Xform xform = kIdentityXform;
  std::vector<std::uint32_t> items;
  Color4 modulate = kWhite;  // new at /5 (render-stream.md "Canvases and items"): canvas_f32 grows 6 -> 10
};

}  // namespace rs2
}  // namespace grc

#endif  // GRC_RS2_SNAPSHOT_CANVAS_H

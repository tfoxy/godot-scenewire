#ifndef GRC_RS_COMMAND_METHOD_H
#define GRC_RS_COMMAND_METHOD_H

#include "rs2_snapshot.h"

namespace grc::rs {

// The RenderingServer method a supported command came from (the item-level entry's `op`).
inline const char *rs_method_name(rs2::CommandKind kind) {
  switch (kind) {
    case rs2::CommandKind::AddRect: return "canvas_item_add_rect";
    case rs2::CommandKind::AddTextureRect: return "canvas_item_add_texture_rect";
    case rs2::CommandKind::AddTextureRectRegion: return "canvas_item_add_texture_rect_region";
    case rs2::CommandKind::AddMsdfTextureRectRegion: return "canvas_item_add_msdf_texture_rect_region";
    case rs2::CommandKind::AddLine: return "canvas_item_add_line";
    case rs2::CommandKind::AddPolyline: return "canvas_item_add_polyline";
    case rs2::CommandKind::AddMultiline: return "canvas_item_add_multiline";
    case rs2::CommandKind::AddCircle: return "canvas_item_add_circle";
    case rs2::CommandKind::AddPrimitive: return "canvas_item_add_primitive";
    case rs2::CommandKind::AddPolygon: return "canvas_item_add_polygon";
    case rs2::CommandKind::AddTriangleArray: return "canvas_item_add_triangle_array";
    case rs2::CommandKind::AddNinePatch: return "canvas_item_add_nine_patch";
    case rs2::CommandKind::AddMesh: return "canvas_item_add_mesh";
    case rs2::CommandKind::AddSetTransform: return "canvas_item_add_set_transform";
    case rs2::CommandKind::AddClipIgnore: return "canvas_item_add_clip_ignore";
    case rs2::CommandKind::AddMultimesh: return "canvas_item_add_multimesh";
    case rs2::CommandKind::AddParticles: return "canvas_item_add_particles";
    case rs2::CommandKind::Unsupported: break;
  }
  return "";
}

}  // namespace grc::rs
#endif

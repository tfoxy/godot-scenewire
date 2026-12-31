#ifndef GRC_RS_TEXTURE_STATUS_H
#define GRC_RS_TEXTURE_STATUS_H

#include "rs2_snapshot.h"

namespace grc::rs {

// Draw commands follow one proxy and a canvas texture's diffuse channel.
// Material parameters and shader defaults test the named entry itself.
inline bool draw_texture_unsupported(const rs2::Snapshot &state, std::uint32_t id) {
  using namespace rs2;
  const auto texture = [&](std::uint32_t key) {
    const auto *t = state.textures.find(key);
    if (t && t->kind == TextureKind::Proxy && t->status == TextureStatus::Ok)
      return t->has_target ? state.textures.find(t->target) : nullptr;
    return t;
  };
  const auto *t = texture(id);
  if (!t) return false;
  if (t->status == TextureStatus::Unsupported) return true;
  if (t->has_canvas && t->canvas.has_diffuse) {
    const auto *diffuse = texture(t->canvas.diffuse);
    return diffuse && diffuse->status == TextureStatus::Unsupported;
  }
  return false;
}

}  // namespace grc::rs
#endif

// What a resource_hint in force must agree with (render-stream.md "Resource hint and unhint
// records"). The hash names a texture's decoded bytes only: two textures share it and can differ in
// what else a hint states, and a receiver refuses a stream (`hint-meta`) whose state holds such a
// texture beside the hint. The live connections (rs_hints.cpp) and the file publisher
// (rs_publish.cpp) both judge with these, each against the hint as it was sent to that sink.
//
// Header-only: the publisher's tests link without rs_hints.cpp.

#ifndef GRC_RS_HINT_META_H
#define GRC_RS_HINT_META_H

#include "rs2_snapshot.h"
#include "rs_records.h"

namespace grc {
namespace rs {
namespace hints {

// Textures a hint can be held against.
inline bool is_hinted_kind(const rs2::TextureEntry &texture) {
  return texture.kind == rs2::TextureKind::Image && texture.status == rs2::TextureStatus::Ok &&
         texture.has_hash;
}

// Whether `texture`, of the hint's hash, states something else than `hint`: the fields the
// receivers compare, variants only where both list one of the same encoding.
inline bool contradicts(const rs2::ResourceHint &hint, const rs2::TextureEntry &texture) {
  if (!texture.has_format || texture.format != hint.format ||
      texture.has_source_format != hint.has_source_format ||
      (hint.has_source_format && texture.source_format != hint.source_format) ||
      texture.width != hint.width || texture.height != hint.height ||
      texture.mipmaps != hint.mipmaps || texture.payload_bytes != hint.payload_bytes) {
    return true;
  }
  for (const rs2::TextureVariant &ours : texture.variants) {
    for (const rs2::TextureVariant &theirs : hint.variants) {
      if (theirs.encoding != ours.encoding) {
        continue;
      }
      if (theirs.hash != ours.hash || theirs.payload_bytes != ours.payload_bytes ||
          theirs.has_format != ours.has_format ||
          (ours.has_format && theirs.format != ours.format) ||
          theirs.has_params != ours.has_params ||
          (ours.has_params && theirs.params != ours.params) ||
          theirs.opacity_hash != ours.opacity_hash ||
          (!ours.opacity_hash.empty() &&
           theirs.opacity_payload_bytes != ours.opacity_payload_bytes)) {
        return true;
      }
      break;
    }
  }
  return false;
}

// Calls `visit` for each ok image of `target` that `previous` does not share (all of them when
// `previous` is null): the textures a sink that holds `previous` has not been judged against.
template <typename Visit>
void each_new_image(const rs2::SharedTable<rs2::TextureEntry> *previous,
                    const rs2::SharedTable<rs2::TextureEntry> &target, Visit visit) {
  const auto one = [&visit](const rs2::TextureEntry &texture) {
    if (is_hinted_kind(texture)) {
      visit(texture);
    }
  };
  if (previous == nullptr) {
    for (const rs2::TextureEntry &texture : target) {
      one(texture);
    }
    return;
  }
  records_detail::differing_entries(*previous, target, [](const rs2::TextureEntry &) {}, one);
}

}  // namespace hints
}  // namespace rs
}  // namespace grc

#endif  // GRC_RS_HINT_META_H

// The snapshot a connection without the ASTC grant is sent by a host of delivery mode `astc`: its
// texture entries list no ASTC variant and no pending key, so the connection's transactions are those
// of a `passthrough` host. Everything else is shared with the source snapshot, payloads included.
//
// One projector follows one sequence of snapshots and rewrites only the entries that moved.
#ifndef GRC_RS_PASSTHROUGH_VIEW_H
#define GRC_RS_PASSTHROUGH_VIEW_H

#include <cstdint>
#include <memory>
#include <unordered_set>
#include <utility>

#include "rs2_diff.h"
#include "rs_captured.h"
#include "rs_records.h"

namespace grc {
namespace rs {

class PassthroughView {
 public:
  // `source` itself when no entry of it names ASTC.
  std::shared_ptr<const Captured> project(const std::shared_ptr<const Captured> &source) {
    const auto &textures = source->state.textures;
    records_detail::differing_entries(
        source_, textures,
        [&](const rs2::TextureEntry &entry) {
          if (textures.find(entry.id) != nullptr) return;
          projected_.erase(entry.id);
          stripped_.erase(entry.id);
        },
        [&](const rs2::TextureEntry &entry) {
          rs2::TextureEntry plain = entry;
          const auto dropped = std::erase_if(plain.variants, [](const rs2::TextureVariant &variant) {
            return rs2::is_astc(variant.encoding);
          });
          if (dropped == 0 && !entry.pending_astc && !entry.pending_astc4096) {
            stripped_.erase(entry.id);
          } else {
            stripped_.insert(entry.id);
          }
          plain.pending_astc = plain.pending_astc4096 = false;
          // An entry that moved in its ASTC part only keeps its storage, and so costs no diff.
          const auto *old = projected_.find(entry.id);
          if (old == nullptr || rs2::texture_entry_difference(*old, plain) != nullptr) {
            projected_.set(std::move(plain));
          }
        });
    source_ = textures;
    if (stripped_.empty()) return source;
    auto view = std::make_shared<Captured>(*source);
    view->state.textures = projected_;
    view->names_without_astc = true;
    return view;
  }

 private:
  rs2::SharedTable<rs2::TextureEntry> source_;
  rs2::SharedTable<rs2::TextureEntry> projected_;
  std::unordered_set<std::uint32_t> stripped_;
};

}  // namespace rs
}  // namespace grc

#endif  // GRC_RS_PASSTHROUGH_VIEW_H

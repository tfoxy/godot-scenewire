// What this session already derived from a block texture's bytes.
//
// A game frees and reloads the same textures. The texture's own payload is built and hashed first;
// when that hash was derived before, the decoded payload's facts, the block variant, the opacity map
// and the page previews are the same, so the engine decode, the decoded copy and its hash, its coding
// and the opacity derivation are all skipped.
//
// The memo keeps facts and small results, not textures: bodies are held weakly. With no live decoded
// body it answers only while the payload may be held as a recipe (rs_payload_recipe.h); a receiver that
// needs the bytes gets the whole derivation. A copy that failed is never kept. Two workers with the same
// new source may both derive it.
//
// Engine-free and thread-safe.
#ifndef GRC_RS_TEXTURE_MEMO_H
#define GRC_RS_TEXTURE_MEMO_H

#include <cstddef>
#include <cstdint>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

#include "rs_captured.h"
#include "rs_payload_rest.h"
#include "rs_resource_log.h"
#include "rs_texture_source.h"

namespace grc::rs {

class TextureMemo final : private SiblingObserver {
 public:
  TextureMemo() = default;
  ~TextureMemo();
  TextureMemo(const TextureMemo &) = delete;
  TextureMemo &operator=(const TextureMemo &) = delete;

  static constexpr std::size_t kMaxEntries = 8192;  // least recently used out first
  // Opacity maps, their forms in the second coding, and page previews. Holds as soon as a second
  // coding is made, without a call.
  static constexpr std::uint64_t kMaxBytes = std::uint64_t{16} << 20;

  // A session's start (`enabled` false while a sabotage acts on what a derivation makes or holds) and
  // end. Both empty it.
  void start(bool enabled);
  void stop();
  bool active() const;

  // `source_hash` names the block payload `block`. True: `*copy` and `*bytes` are what the derivation
  // gave before, bodies at rest and included, with the copy's times zero. False: both unchanged. `block`
  // was just built by the caller, and no other thread has it.
  bool recall(const std::string &source_hash, const PayloadPtr &block, PayloadCopy *copy, PayloadPtr *bytes);
  // Records a finished derivation with its bodies as held. Ignores one that is not ok or has no block
  // variant.
  void remember(const PayloadCopy &copy, const PayloadPtr &bytes);

  struct Stats {
    std::uint64_t entries = 0, bytes = 0;  // held now
    std::uint64_t hits = 0, bytes_skipped = 0, evicted = 0;
  };
  Stats stats();

 private:
  struct Entry {
    std::string key;
    PayloadCopy facts;  // no bodies
    std::weak_ptr<const PayloadBytes> block, body;
    PayloadPtr opacity;
    std::shared_ptr<const PagePreviews> previews;
    bool block_shrinks = true;  // whether the coding at rest made the block payload smaller
    std::uint64_t bytes = 0;
  };
  using Entries = std::list<Entry>;
  void drop_locked(Entries::iterator it, Entries *gone);
  // Evicts down to the limits.
  void trim_locked(Entries *gone);
  void sibling_made(const PayloadPtr &body) override;

  mutable std::mutex mutex_;
  bool active_ = false;
  Entries entries_;  // most recently used first
  std::unordered_map<std::string, Entries::iterator> by_key_;
  std::unordered_multimap<const PayloadBytes *, Entries::iterator> by_opacity_;
  Stats stats_;
};

TextureMemo &texture_memo();

}  // namespace grc::rs

#endif  // GRC_RS_TEXTURE_MEMO_H

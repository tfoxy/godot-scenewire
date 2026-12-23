#include "rs_texture_memo.h"

#include <utility>

#include "rs_payload_recipe.h"
#include "rs_payload_rest.h"

namespace grc::rs {
namespace {
std::uint64_t kept_bytes(const PayloadPtr &opacity, const std::shared_ptr<const PagePreviews> &previews) {
  return (opacity != nullptr ? opacity->held_bytes() + sibling_held_bytes(opacity) : 0) +
         (previews != nullptr ? previews->bytes() : 0);
}
}  // namespace

TextureMemo::~TextureMemo() { stop(); }

void TextureMemo::start(bool enabled) {
  stop();
  if (enabled) add_sibling_observer(this);
  std::lock_guard<std::mutex> lock(mutex_);
  stats_ = Stats();
  active_ = enabled;
}

void TextureMemo::stop() {
  remove_sibling_observer(this);  // before the lock, which an observer call takes
  Entries gone;  // freed outside the lock
  std::lock_guard<std::mutex> lock(mutex_);
  active_ = false;
  by_key_.clear();
  by_opacity_.clear();
  gone.swap(entries_);
  stats_.entries = stats_.bytes = 0;
}

bool TextureMemo::active() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return active_;
}

bool TextureMemo::recall(const std::string &source_hash, const PayloadPtr &block, PayloadCopy *copy,
                         PayloadPtr *bytes) {
  PayloadCopy out;
  PayloadPtr body;
  std::shared_ptr<const PagePreviews> previews;
  bool block_shrinks = true;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto found = active_ ? by_key_.find(source_hash) : by_key_.end();
    if (found == by_key_.end()) return false;
    const auto it = found->second;
    body = it->body.lock();
    entries_.splice(entries_.begin(), entries_, it);
    out = it->facts;
    out.opacity_bytes = it->opacity;
    previews = it->previews;
    block_shrinks = it->block_shrinks;
    out.block_bytes = it->block.lock();
  }
  // Only this copy is coded or written to: the entry's body is shared, and at rest already.
  const bool fresh = out.block_bytes == nullptr;
  if (fresh) out.block_bytes = block;
  if ((body == nullptr || unmade(body)) && !recipe_wanted(out)) return false;
  if (fresh && block_shrinks) code_at_rest(&out.block_bytes);
  else if (fresh) block->rest_tried = true;
  if (body == nullptr) {
    body = make_recipe(&out, std::move(previews));
    if (body == nullptr) return false;
  }
  *copy = std::move(out);
  *bytes = std::move(body);
  std::lock_guard<std::mutex> lock(mutex_);
  if (const auto found = by_key_.find(source_hash); found != by_key_.end()) {
    found->second->body = *bytes;
    found->second->block = copy->block_bytes;
  }
  ++stats_.hits;
  stats_.bytes_skipped += static_cast<std::uint64_t>(copy->payload_bytes);
  return true;
}

void TextureMemo::remember(const PayloadCopy &copy, const PayloadPtr &bytes) {
  if (copy.status != "ok" || copy.source_format < 0 || copy.hash.empty() || bytes == nullptr ||
      copy.block_hash.empty() || copy.block_bytes == nullptr) {
    return;
  }
  Entry entry;
  entry.key = copy.block_hash;
  entry.facts = copy;
  entry.facts.block_bytes.reset();
  entry.facts.opacity_bytes.reset();
  entry.facts.copy_ns = entry.facts.hash_ns = entry.facts.decode_ns = 0;
  entry.block = copy.block_bytes;
  entry.body = bytes;
  entry.opacity = copy.opacity_bytes;
  if (bytes->decoded_from != nullptr) entry.previews = bytes->decoded_from->previews;
  entry.block_shrinks = copy.block_bytes->coded() || !copy.block_bytes->rest_tried;
  Entries gone;
  std::lock_guard<std::mutex> lock(mutex_);
  if (!active_) return;
  if (const auto found = by_key_.find(entry.key); found != by_key_.end()) drop_locked(found->second, &gone);
  entries_.push_front(std::move(entry));
  Entry &added = entries_.front();
  by_key_[added.key] = entries_.begin();
  if (added.opacity != nullptr) by_opacity_.emplace(added.opacity.get(), entries_.begin());
  // Weighed once sibling_made() can find it, so a second coding made meanwhile is counted here or there.
  added.bytes = kept_bytes(added.opacity, added.previews);
  stats_.bytes += added.bytes;
  trim_locked(&gone);
}

void TextureMemo::drop_locked(Entries::iterator it, Entries *gone) {
  stats_.bytes -= it->bytes;
  by_key_.erase(it->key);
  const auto [first, last] = by_opacity_.equal_range(it->opacity.get());
  for (auto at = first; at != last; ++at) {
    if (at->second == it) {
      by_opacity_.erase(at);
      break;
    }
  }
  gone->splice(gone->end(), entries_, it);
}

void TextureMemo::sibling_made(const PayloadPtr &body) {
  Entries gone;  // freed outside the lock
  std::lock_guard<std::mutex> lock(mutex_);
  const auto [first, last] = by_opacity_.equal_range(body.get());
  if (first == last) return;
  for (auto at = first; at != last; ++at) {
    Entry &entry = *at->second;
    const std::uint64_t now = kept_bytes(entry.opacity, entry.previews);
    stats_.bytes += now - entry.bytes;
    entry.bytes = now;
  }
  trim_locked(&gone);
}

void TextureMemo::trim_locked(Entries *gone) {
  while (!entries_.empty() && (entries_.size() > kMaxEntries || stats_.bytes > kMaxBytes)) {
    drop_locked(std::prev(entries_.end()), gone);
    ++stats_.evicted;
  }
}

TextureMemo::Stats TextureMemo::stats() {
  std::lock_guard<std::mutex> lock(mutex_);
  stats_.entries = entries_.size();
  return stats_;
}

TextureMemo &texture_memo() {
  static TextureMemo memo;
  return memo;
}

}  // namespace grc::rs

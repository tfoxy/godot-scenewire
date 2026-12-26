#include "rs_hints.h"
#include "rs_payload_recipe.h"
#include "rs_dev_paths.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <random>

#include "rs2_codec.h"

namespace grc {
namespace rs {
namespace hints {

bool parse_sabotage(const char *value, Sabotage *out, std::string *why) {
  *out = Sabotage::None;
  if (value == nullptr || value[0] == '\0') {
    return true;
  }
#if SCENEWIRE_DEV_PATHS
  if (std::strcmp(value, "hint-unknown-hash") == 0) {
    *out = Sabotage::UnknownHash;
  } else if (std::strcmp(value, "hint-early-unhint") == 0) {
    *out = Sabotage::EarlyUnhint;
  } else if (std::strcmp(value, "hint-edited-path") == 0) {
    *out = Sabotage::EditedPath;
  } else {
    *why = std::string("GRC_HINT_SABOTAGE=") + value +
           " (expected hint-unknown-hash, hint-early-unhint or hint-edited-path)";
    return false;
  }
  return true;
#else
  // Release builds read no sabotage switch (GRC_TEST_SWITCH), so `value` is always unset there.
  (void)why;
  return true;
#endif
}

const char *sabotage_name(Sabotage sabotage) {
  switch (sabotage) {
    case Sabotage::UnknownHash: return "hint-unknown-hash";
    case Sabotage::EarlyUnhint: return "hint-early-unhint";
    case Sabotage::EditedPath: return "hint-edited-path";
    case Sabotage::None: break;
  }
  return "none";
}

std::vector<SelectedSource> select_sources(ResourceHintMode mode, const ResourceHintPaths &paths,
                                           const std::vector<SourceCandidate> &sources,
                                           std::vector<bool> &path_seen) {
  std::vector<SelectedSource> selected;
  if (mode == ResourceHintMode::Off) return selected;
  for (std::size_t i = 0; i < sources.size(); ++i) {
    const auto &source = sources[i];
    if (mode == ResourceHintMode::On) {
      selected.push_back({i, source.origin, 0});
      continue;
    }
    const auto match = paths.index.find(source.path);
    if (match == paths.index.end()) continue;
    path_seen[match->second] = true;
    if (keep_path(source.edited, Sabotage::None)) {
      selected.push_back({i, rs2::HintCause::Integrator, match->second});
    }
  }
  if (mode == ResourceHintMode::Integrator) {
    std::stable_sort(selected.begin(), selected.end(),
                     [](const SelectedSource &a, const SelectedSource &b) {
                       return a.path_index < b.path_index;
                     });
  }
  return selected;
}

std::uint64_t at_rest_bytes(const Entry &entry, const SiblingBytes &sibling) {
  const auto one = [&sibling](const PayloadPtr &body) -> std::uint64_t {
    if (body == nullptr) {
      return 0;
    }
    return body->held_bytes() + (sibling ? sibling(body) : 0);
  };
  std::uint64_t total = one(entry.body);
  for (auto body = entry.variant_bodies.begin(); body != entry.variant_bodies.end(); ++body) {
    bool astc = false;
    bool other = false;
    for (const auto &variant : entry.hint.variants) {
      if (variant.hash != body->first && variant.opacity_hash != body->first) continue;
      (rs2::is_astc(variant.encoding) ? astc : other) = true;
    }
    if (!other && astc) continue;
    // A proof an ASTC variant shares with another one is listed twice, and counted for the other.
    if (astc && std::any_of(entry.variant_bodies.begin(), body,
                            [&](const auto &b) { return b.first == body->first; }))
      continue;
    total += one(body->second);
  }
  // A decoded payload held as a recipe keeps its block body alive: weighed once, here when the hint
  // does not list it.
  const PayloadPtr block = recipe_block(entry.body);
  if (block != nullptr && std::none_of(entry.variant_bodies.begin(), entry.variant_bodies.end(),
                                       [&block](const auto &b) { return b.second == block; })) {
    total += one(block);
  }
  return total;
}

namespace {

std::string random_hash() {
  static const char kDigits[] = "0123456789abcdef";
  std::random_device device;
  std::mt19937_64 rng((static_cast<std::uint64_t>(device()) << 32) ^ device());
  std::string out(64, '0');
  for (char &c : out) {
    c = kDigits[rng() & 0xf];
  }
  return out;
}

void encode_records(Entry *entry) {
  const auto encode = [](const rs2::ResourceHint &hint) {
    return std::make_shared<const std::vector<std::uint8_t>>(rs2::encode_resource_hint(hint));
  };
  entry->record = encode(entry->hint);
  entry->described = std::make_shared<const rs2::ResourceHint>(entry->hint);
  rs2::ResourceHint plain = entry->hint;
  const auto dropped = std::erase_if(plain.variants, [](const rs2::TextureVariant &variant) {
    return rs2::is_astc(variant.encoding);
  });
  entry->passthrough_record = dropped != 0 ? encode(plain) : entry->record;
  entry->passthrough_described = dropped != 0
                                     ? std::make_shared<const rs2::ResourceHint>(std::move(plain))
                                     : entry->described;
}

void touch(Sent *sent) {
  static std::atomic<std::uint64_t> last{0};
  sent->revision = last.fetch_add(1, std::memory_order_relaxed) + 1;
}

std::shared_ptr<Entry> make_entry(Source source, std::uint64_t priority) {
  auto entry = std::make_shared<Entry>();
  entry->hint = std::move(source.hint);
  entry->hint.priority = priority;
  entry->rid = source.rid;
  entry->origin = source.origin;
  entry->body = std::move(source.body);
  entry->variant_bodies = std::move(source.variant_bodies);
  entry->hold = source.hold;
  entry->version = source.version;
  encode_records(entry.get());
  return entry;
}

bool lists(const std::vector<std::pair<std::string, PayloadPtr>> &bodies, const std::string &name) {
  return std::any_of(bodies.begin(), bodies.end(), [&name](const auto &b) { return b.first == name; });
}

}  // namespace

bool Table::add(Source source, Sabotage sabotage) {
  if (source.hint.hash.empty() || by_hash_.count(source.hint.hash) != 0) {
    return false;
  }
  ++revision_;
  // A removed entry of the same hash may still be referenced; the new one shares its hash, so
  // collect() lets the removed one go once nothing needs it apart.
  const bool first = next_priority_ == 0;
  Source fake;
  if (sabotage == Sabotage::UnknownHash && first) {
    // hint-unknown-hash: one hint of a hash nothing holds, shaped as the first real one.
    fake.hint = source.hint;
    fake.hint.hash = random_hash();
    fake.hint.variants.clear();
    fake.hint.has_path = false;
    fake.hint.path.clear();
  }
  std::shared_ptr<Entry> entry = make_entry(std::move(source), next_priority_++);
  // A sink that got the removed entry's record, and no unhint yet, can still fetch what it named.
  // Each body once, however often the hint leaves and returns before a viewer is told.
  if (const auto gone = removed_.find(entry->hint.hash); gone != removed_.end()) {
    for (const auto *bodies : {&gone->second->variant_bodies, &gone->second->earlier_bodies}) {
      for (const auto &body : *bodies) {
        if (!lists(entry->variant_bodies, body.first) && !lists(entry->earlier_bodies, body.first))
          entry->earlier_bodies.push_back(body);
      }
    }
  }
  by_hash_[entry->hint.hash] = entry;
  order_.push_back(entry);
  if (!fake.hint.hash.empty()) {
    std::shared_ptr<Entry> unknown = make_entry(std::move(fake), next_priority_++);
    by_hash_[unknown->hint.hash] = unknown;
    order_.push_back(unknown);
  }
  return true;
}

void Table::refresh(const std::string &hash, std::uint64_t version, const GeneratedHold &hold,
                    std::vector<rs2::TextureVariant> variants,
                    std::vector<std::pair<std::string, PayloadPtr>> bodies) {
  const auto it = by_hash_.find(hash);
  if (it == by_hash_.end()) return;
  Entry &entry = *it->second;
  ++revision_;  // the pins and the budget read the bodies replaced here
  entry.version = version;
  entry.hold = hold;
  for (auto &body : entry.variant_bodies) {
    if (!lists(bodies, body.first) && !lists(entry.earlier_bodies, body.first))
      entry.earlier_bodies.push_back(std::move(body));
  }
  entry.hint.variants = std::move(variants);
  entry.variant_bodies = std::move(bodies);
  encode_records(&entry);
}

bool Table::remove(const std::string &hash) {
  const auto it = by_hash_.find(hash);
  if (it == by_hash_.end()) {
    return false;
  }
  ++revision_;
  it->second->removed = true;
  it->second->admitted = false;
  removed_[hash] = it->second;
  by_hash_.erase(it);
  return true;
}

void Table::clear() {
  ++revision_;
  for (auto &entry : by_hash_) {
    entry.second->removed = true;
    entry.second->admitted = false;
    removed_[entry.first] = entry.second;
  }
  by_hash_.clear();
  admitted_bytes_ = 0;
}

void Table::set_in_state(const std::function<bool(const std::string &)> &in_state) {
  for (auto &entry : by_hash_) {
    entry.second->in_state = in_state(entry.first);
  }
}

std::uint64_t Table::walk(const SiblingBytes &sibling) {
  std::uint64_t dropped = 0;
  std::uint64_t total = 0;
  bool full = false;
  bool changed = false;
  const auto admit = [&changed](Entry &entry, bool admitted) {
    changed = changed || entry.admitted != admitted;
    entry.admitted = admitted;
  };
  for (const std::shared_ptr<Entry> &entry : order_) {
    if (entry->removed) {
      continue;
    }
    if (entry->in_state) {
      admit(*entry, true);
      continue;
    }
    const std::uint64_t bytes = at_rest_bytes(*entry, sibling);
    const bool fits = !full && total + bytes <= budget_;
    if (fits) {
      total += bytes;
      admit(*entry, true);
      continue;
    }
    full = true;  // a strict priority prefix: nothing after the first misfit is admitted
    if (entry->admitted) {
      ++dropped;
    }
    admit(*entry, false);
  }
  if (changed) {
    ++revision_;
  }
  admitted_bytes_ = total;
  return dropped;
}

void Table::collect(const std::function<bool(const std::string &)> &referenced) {
  if (removed_.empty()) {
    return;  // every removed entry of order_ is held by removed_ until this lets it go
  }
  for (auto it = removed_.begin(); it != removed_.end();) {
    const bool shadowed = by_hash_.count(it->first) != 0;
    if (shadowed || !referenced(it->first)) {
      it = removed_.erase(it);
      ++revision_;
    } else {
      ++it;
    }
  }
  // order_ keeps live entries and the removed ones still held.
  order_.erase(std::remove_if(order_.begin(), order_.end(),
                              [this](const std::shared_ptr<Entry> &entry) {
                                if (!entry->removed) {
                                  return false;
                                }
                                const auto it = removed_.find(entry->hint.hash);
                                return it == removed_.end() || it->second != entry;
                              }),
               order_.end());
}

std::vector<const Entry *> Table::live() const {
  std::vector<const Entry *> out;
  out.reserve(by_hash_.size());
  for (const std::shared_ptr<Entry> &entry : order_) {
    if (!entry->removed) {
      out.push_back(entry.get());
    }
  }
  return out;
}

const Entry *Table::find(const std::string &hash) const {
  const auto it = by_hash_.find(hash);
  return it == by_hash_.end() ? nullptr : it->second.get();
}

const Entry *Table::held(const std::string &hash) const {
  const Entry *live = find(hash);
  if (live != nullptr) {
    return live;
  }
  const auto it = removed_.find(hash);
  return it == removed_.end() ? nullptr : it->second.get();
}

void diff(const Table &table, Sent *sent, std::uint64_t frame, Sabotage sabotage, std::size_t max,
          Diff *out, Viewer viewer) {
  *out = Diff();
  // Unhints: a sent hash whose entry left the table or the budget (or, under hint-early-unhint,
  // any hint sent at an earlier callback).
  for (auto it = sent->hinted.begin(); it != sent->hinted.end();) {
    const Entry *entry = table.find(it->first);
    if (it->second.spent) {
      // Forget a spent hash once its entry is gone, so a later entry of it may be hinted again. The
      // cap can hide the absence from this walk; the later entry has another priority.
      if (entry == nullptr || entry->hint.priority != it->second.described->priority) {
        it = sent->hinted.erase(it);
        touch(sent);
      } else {
        ++it;
      }
      continue;
    }
    const bool gone = entry == nullptr || !entry->admitted;
    const bool early = !gone && sabotage == Sabotage::EarlyUnhint && it->second.frame < frame;
    if (!gone && !early) {
      ++it;
      continue;
    }
    if (out->records.size() >= max) {
      return;
    }
    out->records.push_back(
        std::make_shared<const std::vector<std::uint8_t>>(rs2::encode_resource_unhint(it->first)));
    out->unhinted.push_back(it->first);
    touch(sent);
    if (early) {
      it->second.spent = true;
      ++it;
    } else {
      it = sent->hinted.erase(it);
    }
  }
  // The new hints, up to the allowance, then judged in one pass over the viewer's textures.
  std::vector<const Entry *> fresh;
  for (const Entry *entry : table.live()) {
    if (out->records.size() + fresh.size() >= max) {
      break;
    }
    // An entry the captured state already names reaches the sink through its transactions.
    if (!entry->admitted || entry->in_state || sent->hinted.count(entry->hint.hash) != 0) {
      continue;
    }
    if (viewer.astc && viewer.demand.waits_for(entry->hold)) continue;
    fresh.push_back(entry);
  }
  if (fresh.empty()) {
    return;
  }
  const auto described = [&viewer](const Entry &entry) -> const auto & {
    return viewer.astc ? entry.described : entry.passthrough_described;
  };
  std::vector<bool> disagrees(fresh.size(), false);
  if (viewer.textures != nullptr) {
    std::unordered_map<std::string, std::size_t> at;
    for (std::size_t i = 0; i < fresh.size(); ++i) {
      at.emplace(fresh[i]->hint.hash, i);
    }
    each_new_image(nullptr, *viewer.textures, [&](const rs2::TextureEntry &texture) {
      const auto found = at.find(texture.hash);
      if (found != at.end() && contradicts(*described(*fresh[found->second]), texture)) {
        disagrees[found->second] = true;
      }
    });
  }
  for (std::size_t i = 0; i < fresh.size(); ++i) {
    const Entry *entry = fresh[i];
    sent->hinted[entry->hint.hash] = Sent::Hinted{frame, disagrees[i], described(*entry)};
    touch(sent);
    if (disagrees[i]) {
      continue;  // held back
    }
    out->records.push_back(viewer.astc ? entry->record : entry->passthrough_record);
    out->hinted.push_back(entry);
  }
}

void withdraw(Sent *sent, const rs2::SharedTable<rs2::TextureEntry> *previous,
              const rs2::SharedTable<rs2::TextureEntry> &target, std::vector<std::string> *out) {
  if (std::all_of(sent->hinted.begin(), sent->hinted.end(),
                  [](const auto &hinted) { return hinted.second.spent; })) {
    return;  // nothing in force
  }
  each_new_image(previous, target, [&](const rs2::TextureEntry &texture) {
    const auto found = sent->hinted.find(texture.hash);
    if (found == sent->hinted.end() || found->second.spent ||
        !contradicts(*found->second.described, texture)) {
      return;
    }
    found->second.spent = true;
    out->push_back(found->first);
    touch(sent);
  });
}

void pinned(const Table &table, const std::vector<const Sent *> &sinks,
            std::map<std::string, PayloadPtr> *out) {
  out->clear();
  const auto add = [out](const Entry &entry) {
    if (entry.body == nullptr) {
      return;
    }
    (*out)[entry.hint.hash] = entry.body;
    for (const auto *bodies : {&entry.variant_bodies, &entry.earlier_bodies}) {
      for (const auto &variant : *bodies) {
        if (variant.second != nullptr) {
          // The first body under a hash is the one at_rest_bytes() counts, so it is the one served:
          // a sibling is made beside the served body.
          out->emplace(variant.first, variant.second);
        }
      }
    }
  };
  for (const Entry *entry : table.live()) {
    if (entry->admitted) {
      add(*entry);
    }
  }
  for (const Sent *sink : sinks) {
    if (sink == nullptr) {
      continue;
    }
    for (const auto &hinted : sink->hinted) {
      if (hinted.second.spent || out->count(hinted.first) != 0) {
        continue;
      }
      const Entry *entry = table.held(hinted.first);
      if (entry != nullptr) {
        add(*entry);
      }
    }
  }
}

std::uint64_t Refresh::walk(Table *table, const std::function<bool(const std::string &)> &in_state,
                            std::uint64_t state_revision, const SiblingBytes &sibling,
                            std::uint64_t sibling_generation) {
  if (walked_ && walk_table_ == table->revision() && walk_state_ == state_revision &&
      walk_siblings_ == sibling_generation) {
    return 0;  // the same walk again admits the same entries and drops none
  }
  ++walks_;
  table->set_in_state(in_state);
  const std::uint64_t dropped = table->walk(sibling);
  walked_ = true;
  walk_table_ = table->revision();
  walk_state_ = state_revision;
  walk_siblings_ = sibling_generation;
  return dropped;
}

bool Refresh::pins(const Table &table, const std::vector<const Sent *> &sinks, const void *holder,
                   std::map<std::string, PayloadPtr> *out) {
  std::vector<std::uint64_t> revisions;
  revisions.reserve(sinks.size());
  for (const Sent *sink : sinks) {
    revisions.push_back(sink != nullptr ? sink->revision : 0);
  }
  // With no sink nothing is pinned, whatever the table holds.
  if (holder == pin_holder_ && revisions == pin_sinks_ &&
      (revisions.empty() || pin_table_ == table.revision())) {
    return false;
  }
  ++pin_builds_;
  out->clear();
  if (!sinks.empty()) {
    pinned(table, sinks, out);
  }
  pin_holder_ = holder;
  pin_table_ = table.revision();
  pin_sinks_ = std::move(revisions);
  return true;
}

}  // namespace hints
}  // namespace rs
}  // namespace grc

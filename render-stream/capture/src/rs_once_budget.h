#ifndef GRC_RS_ONCE_BUDGET_H
#define GRC_RS_ONCE_BUDGET_H

#include "rs_live.h"
#include "rs_once_hold.h"
#include "rs_resource_store.h"
#include "rs_texture_worker.h"

namespace grc::rs {

inline std::uint64_t once_retained_bytes(const std::vector<const Captured *> &drawings) {
  std::vector<const PayloadMap *> maps;
  for (const auto *drawing : drawings) maps.push_back(&drawing->payloads);
  return payload_union_bytes(maps) + keyed_snapshot_bytes(drawings);
}

inline std::uint64_t once_published_bytes(const Captured &snapshot) {
  if (!snapshot.once_budget_extra) return 0;
  std::uint64_t bytes = snapshot.once_budget_extra->keyed_bytes;
  for (const auto &[hash, _] : snapshot.once_budget_extra->hashes) {
    const auto body = snapshot.payloads.find(hash);
    if (body != snapshot.payloads.end() && body->second) bytes += body->second->held_bytes();
  }
  return bytes;
}

// Record only the additions caused by the one-shot projection, before another
// delivery projection (such as flipbooks) can add its own bodies. HoldBack
// has already waited for every job needed by this publication.
inline bool prepare_once_budget(Captured &snapshot, bool fault, std::string &error) {
  if (!snapshot.once_unprojected) return true;
  if (!snapshot.once_unprojected->pending.empty()) {
    auto original = std::make_shared<Captured>(*snapshot.once_unprojected);
    if (!resolve_captured(original.get(), fault, &error)) return false;
    snapshot.once_unprojected = std::move(original);
  }
  const auto &original = *snapshot.once_unprojected;
  auto extra = std::make_shared<OnceBudgetExtra>();
  extra->generation = snapshot.once_budget_generation;
  const auto none = [](const PayloadMap::value_type &) {};
  diff_shared_maps(original.payloads, snapshot.payloads, none,
      [&](const auto &entry) { extra->hashes.emplace(entry.first, true); },
      [](const auto &, const auto &) {});
  if (snapshot.keyed_bytes > original.keyed_bytes)
    extra->keyed_bytes = snapshot.keyed_bytes - original.keyed_bytes;
  snapshot.once_budget_extra = std::move(extra);
  return true;
}

inline void retire_once_budget(const Captured &snapshot, const rs2::Hub *hub,
                               ServedResources *served, std::uint64_t frame) {
  if (served) {
    const auto maps = hub ? hub->outstanding_serving_payloads() : std::vector<PayloadMap>{};
    std::vector<const PayloadMap *> refs;
    for (const auto &map : maps) refs.push_back(&map);
    served->retire(snapshot.serving_payloads(), refs, frame, nullptr);
  }
}

// Both normal publication and HoldBack's final publication call this after
// the first budget check fails. No outstanding viewer is disconnected: their
// bodies retire when their bases advance. Do not charge the relinquished copies
// again, including on a later callback whose viewer has not advanced yet.
inline bool restore_once_budget(Captured &snapshot, OnceHold &hold, const Captured *previous,
                                const rs2::Hub *hub, ServedResources *served,
                                std::uint64_t limit, std::uint64_t frame,
                                std::uint64_t &bytes) {
  hold.give_up();
  if (snapshot.once_unprojected) {
    auto original = snapshot.once_unprojected;
    auto tweens = snapshot.tweens;
    snapshot = *original;
    snapshot.tweens = std::move(tweens);
  }
  retire_once_budget(snapshot, hub, served, frame);
  return rs2::publication_fits_after_once(snapshot, previous, hub, served, limit, bytes, hold.budget_generation());
}

}  // namespace grc::rs
#endif

#include "rs_mirror.h"

#include "rs_command_digest.h"
#include "rs_flipbooks.h"
#include "rs_texture_delivery.h"
#include "rs_texture_release.h"
#include "rs_texture_worker.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <iterator>
#include <map>
#include <set>
#include <cstring>
#include <memory>
#include <utility>

#include "rs2_codec.h"
#include "rs2_diff.h"
#include "rs_sha256.h"
#include "rs_shader_payload.h"
#include "rs_records.h"
#include "rs_texture_payload.h"
#include "rs_mirror_internal.h"

namespace grc {
namespace rs {

using namespace rs2;  // NOLINT: the wire types are the mirror's own types

// --- textures (G2b2) ----------------------------------------------------------------

namespace {

bool reason_from_text(const std::string &text, TextureReason *out) {
  static const std::pair<const char *, TextureReason> kReasons[] = {
      {"unsupported-format", TextureReason::UnsupportedFormat},
      {"payload-too-large", TextureReason::PayloadTooLarge},
      {"payload-unavailable", TextureReason::PayloadUnavailable},
      {"update-shape-mismatch", TextureReason::UpdateShapeMismatch},
      {"layered-update", TextureReason::LayeredUpdate},
      {"unknown-texture", TextureReason::UnknownTexture},
      {"canvas-texture-channel", TextureReason::CanvasTextureChannel},
  };
  for (const auto &entry : kReasons) {
    if (text == entry.first) {
      *out = entry.second;
      return true;
    }
  }
  return false;
}

// The hook log's shape rule (rs_resource_log.cpp same_shape), so both registries accept and
// refuse the same updates.
bool same_shape(const PayloadCopy &a, const PayloadCopy &b) {
  return a.format == b.format && a.width == b.width && a.height == b.height &&
         a.mipmaps_known == b.mipmaps_known && a.mipmaps == b.mipmaps && a.format >= 0 &&
         a.width >= 0 && a.height >= 0;
}

// The status and payload a copy gives an image texture.
void take_copy(const PayloadCopy &copy, PayloadPtr bytes, TextureStatus *status, bool *has_reason,
               TextureReason *reason, PayloadPtr *held, bool pending = false) {
  if (copy.status == "ok" && (bytes != nullptr || pending)) {
    *status = TextureStatus::Ok;
    *has_reason = false;
    *held = std::move(bytes);
    return;
  }
  *status = TextureStatus::Unsupported;
  *has_reason = true;
  if (!reason_from_text(copy.reason, reason)) {
    *reason = TextureReason::PayloadUnavailable;
  }
  held->reset();
}

}  // namespace

bool Mirror::omits(const char *op, std::uint64_t frame) const {
  if (!omit_armed_.load(std::memory_order_acquire)) {
    return false;  // HC6: no omit-op sabotage this session; no lock
  }
  std::lock_guard<std::mutex> lock(mutex_);
  return omit_op_matches(op, frame);
}

Mirror::Texture *Mirror::find_texture(std::uint64_t rid) {
  const auto it = texture_by_rid_.find(rid);
  return it == texture_by_rid_.end() ? nullptr : textures_.mut(it->second);  // HC4b: marks
}

bool Mirror::texture_ref(std::uint64_t rid, bool *has_tex, std::uint32_t *tex) const {
  if (rid == 0) {
    *has_tex = false;
    *tex = 0;
    return true;
  }
  const auto it = texture_by_rid_.find(rid);
  if (it == texture_by_rid_.end()) {
    return false;
  }
  *has_tex = true;
  *tex = it->second;
  return true;
}

bool Mirror::texture_referenced(std::uint32_t id) const {
  shadow_references();
  return refs_.textures.any(id);
}

void Mirror::reset_basis(Texture *texture) {
  invalidate_live_basis(*texture);
  for (Generated &made : texture->generated) {
    const bool pending = made.pending;  // the published name, which announce_astc() clears
    made = {};
    made.pending = pending;
  }
  texture->astc_held = {};
}

void Mirror::set_basis_submit(BasisSubmit submit, bool live_only, bool can_prepare,
                              std::function<bool()> running) {
  std::lock_guard<std::mutex> lock(mutex_);
  clear_live_basis();
  live_basis_jobs_.clear();
  basis_submit_ = std::move(submit);
  basis_can_prepare_ = can_prepare;
  basis_running_ = std::move(running);
  live_basis_only_ = live_only && static_cast<bool>(basis_submit_);
  if (basis_submit_) live_basis_stats_ = {};
  if (live_basis_only_) {
    live_basis_config_ = texture_delivery_basis_config();
    for (auto &entry : textures_.unmarked()) {
      for (Generated &made : entry.second.generated) made.skipped_for_demand = false;
    }
  }
}

Mirror::LiveBasisStats Mirror::live_basis_stats() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return live_basis_stats_;
}

void Mirror::invalidate_live_basis(Texture &texture) {
  for (Generated &made : texture.generated) invalidate_generated(made);
  if (live_basis_only_) live_basis_unsettled_.erase(texture.id);
}

void Mirror::invalidate_generated(Generated &made) {
  made.skipped_for_demand = false;
  if (!live_basis_only_) return;
  if (made.deferred) {
    live_basis_deferred_.erase(*made.deferred);
    made.deferred.reset();
  }
  if (made.job && made.job->abandon()) ++live_basis_stats_.abandoned;
}

void Mirror::clear_live_basis() {
  auto &textures = textures_.unmarked();
  for (const auto &[id, kind] : live_basis_deferred_) {
    textures.at(id).generated[kind].deferred.reset();
  }
  live_basis_deferred_.clear();
  live_basis_unsettled_.clear();
  for (const auto &job : live_basis_jobs_) {
    if (job->abandon()) ++live_basis_stats_.abandoned;
    const auto it = textures.find(job->id());
    if (it != textures.end() && it->second.generated[job->kind()].job == job) {
      it->second.generated[job->kind()].job.reset();
    }
  }
  clear_warm_images();
  live_basis_demand_ = {};
  live_basis_rescan_ = false;
  // Nothing settles these any more, so no later snapshot may call them pending.
  for (const auto id : astc_pending_) {
    Texture &texture = textures.at(id);
    for (Generated &made : texture.generated) {
      live_basis_stats_.pending_fallback += made.pending;
      made.pending = false;
    }
    textures_.mark(id, &texture);
    ++epoch_;
  }
  astc_pending_.clear();
  astc_recheck_ = false;
}

void Mirror::add_warm_image(const PayloadCopy &copy, PayloadPtr bytes) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!bytes || copy.hash.empty() || !astc_eligible(copy, false, GeneratedKind::Full)) return;
  if (!warm_images_.try_emplace(copy.hash, WarmImage{copy, std::move(bytes), {}, {}}).second) return;
  for (const GeneratedKind kind : kGeneratedKinds) {
    if (astc_eligible(copy, false, kind)) warm_unsettled_.push_back({copy.hash, kind});
  }
}

void Mirror::forget_warm_image(const std::string &hash) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (warm_images_.erase(hash) == 0) return;
  warm_unsettled_.remove_if([&](const WarmWork &work) { return work.hash == hash; });
  for (const auto &job : live_basis_jobs_) {
    if (job->id() == 0 && job->source_hash() == hash && !warm_job_wanted(*job) && job->abandon()) {
      ++live_basis_stats_.abandoned;
    }
  }
}

void Mirror::clear_warm_images() {
  warm_images_.clear();
  warm_unsettled_.clear();
}

// Whether a viewer wants the outcome for the warm image, or for a queued texture that waits for it.
bool Mirror::warm_job_wanted(const BasisJob &job) const {
  const auto warm = warm_images_.find(job.source_hash());
  if (warm != warm_images_.end() && live_basis_demand_.wants(warm->second.copy, job.kind())) return true;
  return std::any_of(live_basis_deferred_.begin(), live_basis_deferred_.end(), [&](const Deferred &work) {
    const Texture *texture = textures_.find(work.id);
    return work.kind == job.kind() && texture->copy.hash == job.source_hash() &&
           live_basis_demand_.wants(texture->copy, work.kind);
  });
}

bool Mirror::astc_eligible(const PayloadCopy &copy, bool updated, GeneratedKind kind) const {
  if (!live_basis_only_ || !basis_can_prepare_ || live_basis_config_.codec != GeneratedCodec::Astc ||
      !generates_kind(live_basis_config_.codec, kind, copy.width, copy.height)) {
    return false;
  }
  const char *format = image_format_name(copy.format);
  return basis_decline(format != nullptr ? format : "", copy.width, copy.height, updated,
                       live_basis_config_.min_px) == BasisResult::Pending;
}

bool Mirror::astc_unsettled(const Texture &texture, GeneratedKind kind) const {
  const Generated &made = texture.generated[kind];
  if (texture.kind != TextureKind::Image || texture.status != TextureStatus::Ok ||
      made.result != BasisResult::Pending || texture.job || !texture.bytes ||
      !astc_eligible(texture.copy, texture.updated, kind)) {
    return false;
  }
  // A running encode finishes, and is attached, even after its last viewer left.
  const bool running = made.job && !(made.job->done() && made.job->outcome().error == "abandoned");
  return running || live_basis_demand_.wants(texture.copy, kind);
}

void Mirror::announce_astc(Texture &texture) {
  // resolve_captured() may have published a name from a held snapshot. If nobody wants that variant
  // any more, the name goes with this mutation, although this table never carried it.
  const BasisDemand held = texture.job ? BasisDemand{} : std::exchange(texture.astc_held, {});
  bool moved = false;
  bool any = false;
  for (const GeneratedKind kind : kGeneratedKinds) {
    Generated &made = texture.generated[kind];
    const bool pending = astc_unsettled(texture, kind);
    any = any || pending;
    if (pending == made.pending) {
      if (pending || !held.wants(texture.copy, kind)) continue;
      ++live_basis_stats_.pending_published;
      ++live_basis_stats_.pending_fallback;
    } else if (pending) {
      ++live_basis_stats_.pending_published;
    } else {
      ++(made.made.hash.empty() ? live_basis_stats_.pending_fallback : live_basis_stats_.pending_settled);
    }
    made.pending = pending;
    moved = true;
  }
  if (!moved) return;
  if (any) {
    astc_pending_.insert(texture.id);
  } else {
    astc_pending_.erase(texture.id);
  }
  textures_.mark(texture.id, &texture);
  ++epoch_;
}

bool Mirror::basis_open(const Texture &texture, GeneratedKind kind, const BasisConfig &config) {
  const Generated &made = texture.generated[kind];
  return texture.kind == TextureKind::Image && texture.status == TextureStatus::Ok &&
         made.result == BasisResult::Pending && !made.job && !made.deferred &&
         generates_kind(config.codec, kind, texture.copy.width, texture.copy.height);
}

void Mirror::consider_live_basis(Texture &texture) {
  if (!live_basis_only_) return;
  for (const GeneratedKind kind : kGeneratedKinds) {
    if (!basis_open(texture, kind, live_basis_config_)) continue;
    if (texture.job) {
      live_basis_unsettled_.insert(texture.id);  // classify the actual copy even without demand
      return;
    }
    Generated &made = texture.generated[kind];
    // A prior demand skip already established eligibility for this content.
    if (!texture.bytes || (!made.skipped_for_demand && decline_basis(texture, live_basis_config_))) {
      return;
    }
    if (!live_basis_demand_.wants(texture.copy, kind)) {
      if (!std::exchange(made.skipped_for_demand, true)) ++live_basis_stats_.skipped;
      continue;
    }
    made.deferred = live_basis_deferred_.insert(live_basis_deferred_.end(), Deferred{texture.id, kind});
    if (std::exchange(made.skipped_for_demand, false)) ++live_basis_stats_.reactivated;
  }
}

std::vector<BasisJobPtr> Mirror::basis_jobs() const {
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<BasisJobPtr> out;
  for (const auto &entry : textures_) {
    for (const Generated &made : entry.second.generated) {
      if (made.job != nullptr && !made.job->done()) out.push_back(made.job);
    }
  }
  return out;
}

bool Mirror::preview_current(std::uint32_t id, std::uint64_t rid, std::uint64_t version,
                             const std::string &hash, std::uint64_t *current_version) const {
  std::lock_guard<std::mutex> lock(mutex_);
  if (rid) {
    const auto found = texture_by_rid_.find(rid);
    if (found == texture_by_rid_.end()) return false;
    id = found->second;
  }
  const auto *texture = textures_.find(id);
  if (!texture || texture->status != rs2::TextureStatus::Ok ||
      texture->kind != rs2::TextureKind::Image || (version && texture->version != version)) return false;
  const bool valid = texture->job ? texture->job->done() && !texture->job->mispredict() && texture->job->actual().hash == hash
                                  : texture->copy.hash == hash;
  if (valid && current_version) *current_version = texture->version;
  return valid;
}

BasisResult Mirror::basis_prepare_result(std::uint64_t rid) const {
  std::lock_guard<std::mutex> lock(mutex_);
  const auto found = texture_by_rid_.find(rid);
  const auto *texture = found == texture_by_rid_.end() ? nullptr : textures_.find(found->second);
  if (!texture || texture->kind != TextureKind::Image) {
    return BasisResult::Unavailable;
  }
  if (texture->status == TextureStatus::Unsupported && texture->has_reason &&
      texture->reason == TextureReason::UnsupportedFormat) {
    return BasisResult::Format;
  }
  if (texture->status != TextureStatus::Ok) {
    return BasisResult::Unavailable;
  }
  if (texture->job && texture->job->done() && texture->job->mispredict()) {
    return BasisResult::Failed;
  }
  if (!texture->job && !texture->bytes) {
    return BasisResult::Unavailable;
  }
  // An ineligible image has the same outcome for each variant.
  static constexpr BasisResult kWorstFirst[] = {
      BasisResult::Pending, BasisResult::Failed, BasisResult::Unavailable, BasisResult::Cancelled,
      BasisResult::StoreFailed, BasisResult::CacheMiss, BasisResult::Encoded};
  const auto codec = texture_delivery_basis_config().codec;
  for (const BasisResult result : kWorstFirst) {
    for (const GeneratedKind kind : kGeneratedKinds) {
      if (generates_kind(codec, kind, texture->copy.width, texture->copy.height) &&
          texture->generated[kind].result == result) {
        return result;
      }
    }
  }
  return texture->generated[GeneratedKind::Full].result;
}

std::size_t Mirror::service_basis(bool attach, bool wait) {
  std::unique_lock<std::mutex> lock(mutex_);
  if (!basis_submit_) {
    return 0;
  }
  if (live_basis_only_) return service_live_basis();
  const BasisConfig config = texture_delivery_basis_config();
  if (wait) {
    // G8kf: the test knob's frame first waits for the texture workers too, so every image has its
    // hash (and its encode queued) whatever the machine's speed.
    for (auto &entry : textures_) {
      if (entry.second.job != nullptr) {
        entry.second.job->wait();
      }
    }
  }
  // 1. Start: every settled ok image whose current content has no Basis outcome yet (D12). HC4b:
  // settling and recovering change only textures in tex_jobbed_, which every snapshot revisits;
  // the attach below marks what it changes.
  for (auto &entry : textures_.unmarked()) {
    Texture &texture = entry.second;
    settle(&texture);
    if (resolve_pending(&texture)) {
      ++epoch_;  // G8kf: the encode below is of the version the receivers will see
    }
    if (texture.bytes == nullptr || texture.job != nullptr) continue;
    for (const GeneratedKind kind : kGeneratedKinds) {
      if (basis_open(texture, kind, config) && !decline_basis(texture, config)) submit_basis(texture, kind);
    }
  }
  // 2. Wait (outside the lock: hooks on other threads keep going; workers never take it).
  if (wait) {
    std::vector<BasisJobPtr> pending;
    for (const auto &entry : textures_) {
      for (const Generated &made : entry.second.generated) {
        if (made.job != nullptr) pending.push_back(made.job);
      }
    }
    lock.unlock();
    for (const BasisJobPtr &job : pending) {
      job->wait();
    }
    lock.lock();
  }
  if (!attach) {
    return 0;
  }
  // 3. Attach: a finished encode of the content the entry still has (D6: equal version).
  std::size_t attached = 0;
  for (auto &entry : textures_.unmarked()) {
    Texture &texture = entry.second;
    for (Generated &made : texture.generated) {
      if (made.job == nullptr || !made.job->done()) continue;
      const BasisJobPtr job = std::move(made.job);
      if (attach_basis(texture, entry.first, *job)) ++attached;
    }
  }
  if (attached != 0) {
    ++epoch_;
  }
  return attached;
}

bool Mirror::decline_basis(Texture &texture, const BasisConfig &config) {
  const char *format = image_format_name(texture.copy.format);
  const BasisResult decline = basis_decline(format != nullptr ? format : "", texture.copy.width,
                                            texture.copy.height, texture.updated, config.min_px);
  if (decline == BasisResult::Pending) return false;
  for (Generated &made : texture.generated) {
    if (made.result == BasisResult::Pending) made.result = decline;
  }
  texture_delivery_note_basis_decline(decline);
  return true;
}

namespace {
BasisJobPtr make_basis_job(std::uint32_t id, std::uint64_t version, const PayloadCopy &copy,
                           const PayloadPtr &bytes, GeneratedKind kind) {
  return std::make_shared<BasisJob>(id, version, copy.hash, bytes, image_format_name(copy.format),
                                    copy.width, copy.height, copy.mipmaps_known && copy.mipmaps,
                                    copy.source_key, kind);
}
}  // namespace

bool Mirror::submit_basis(Texture &texture, GeneratedKind kind) {
  auto job = make_basis_job(texture.id, texture.version, texture.copy, texture.bytes, kind);
  if (!basis_submit_(job)) return false;
  texture_delivery_note_basis_submit();
  texture.generated[kind].job = std::move(job);
  return true;
}

bool Mirror::attach_basis(Texture &texture, std::uint32_t id, const BasisJob &job) {
  const auto &outcome = job.outcome();
  if (outcome.error == "abandoned") return false;
  if (texture.kind != TextureKind::Image || texture.status != TextureStatus::Ok ||
      texture.version != job.version() || texture.copy.hash != job.source_hash()) {
    texture_delivery_note_basis_result(false, true, job);
    return false;
  }
  const bool attached = take_basis_outcome(texture, id, job);
  texture_delivery_note_basis_result(attached, false, job);
  return attached;
}

void Mirror::set_generated(Generated *made, const BasisJob::Outcome &outcome) {
  made->made = {outcome.hash, outcome.params, outcome.body->identity_size(),
                outcome.opacity.hash, outcome.opacity.payload_bytes};
  made->bytes = outcome.body;
  made->opacity = outcome.opacity.body;
}

bool Mirror::take_basis_outcome(Texture &texture, std::uint32_t id, const BasisJob &job) {
  const auto &outcome = job.outcome();
  Generated &made = texture.generated[job.kind()];
  if (!outcome.ok || outcome.body == nullptr || outcome.hash == texture.copy.hash) {
    made.result = outcome.lookup_miss ? BasisResult::CacheMiss : BasisResult::Failed;
    return false;
  }
  textures_.mark(id, &texture);
  set_generated(&made, outcome);
  made.result = outcome.store_failed ? BasisResult::StoreFailed :
      outcome.cache == "hit" ? BasisResult::CacheHit : BasisResult::Encoded;
  return true;
}

void Mirror::update_live_basis_demand(BasisDemand demand) {
  std::lock_guard<std::mutex> lock(mutex_);
  const BasisDemand previous = live_basis_demand_;
  if (!live_basis_only_ || previous == demand) return;
  live_basis_demand_ = demand;
  live_basis_rescan_ = demand.any() && (live_basis_rescan_ || !previous.covers(demand));
  if (demand.covers(previous)) return;
  astc_recheck_ = true;

  auto &textures = textures_.unmarked();
  for (const auto &job : live_basis_jobs_) {
    const auto it = textures.find(job->id());
    const bool wanted = job->id() == 0 ? warm_job_wanted(*job)
                                       : it != textures.end() && demand.wants(it->second.copy, job->kind());
    if (!wanted && job->abandon()) {
      ++live_basis_stats_.abandoned;
    }
  }
  for (auto it = live_basis_deferred_.begin(); it != live_basis_deferred_.end();) {
    auto &texture = textures.at(it->id);
    if (demand.wants(texture.copy, it->kind)) {
      ++it;
    } else {
      Generated &made = texture.generated[it->kind];
      made.deferred.reset();
      it = live_basis_deferred_.erase(it);
      made.skipped_for_demand = true;
      ++live_basis_stats_.skipped;
    }
  }
}

std::size_t Mirror::service_live_basis() {
  auto &textures = textures_.unmarked();
  const bool rescan = std::exchange(live_basis_rescan_, false);
  // Every way out of the queue announces: a finished job in collect(), a dead pool at its submit, a
  // copy that settles into a decline in the unsettled walk, and a dropped demand here. A mutation (an
  // update, a replacement, a free) marks its texture, and the snapshot announces every marked one.
  if (std::exchange(astc_recheck_, false)) {
    for (auto it = astc_pending_.begin(); it != astc_pending_.end();) {
      announce_astc(textures.at(*it++));  // may erase its own id
    }
  }
  std::size_t attached = 0;
  const auto abandoned = [](const BasisJobPtr &job) {
    return job->done() && job->outcome().error == "abandoned";
  };
  // Takes a texture out of the queue with the outcome its content already has.
  const auto settle_deferred = [&](std::list<Deferred>::iterator it, const BasisJob &job) {
    auto &texture = textures.at(it->id);
    if (take_basis_outcome(texture, it->id, job)) ++attached;
    texture.generated[it->kind].deferred.reset();
    announce_astc(texture);
    return live_basis_deferred_.erase(it);
  };
  auto collect = [&](bool reconsider) {
    std::erase_if(live_basis_jobs_, [&](const BasisJobPtr &job) {
      if (!job->done()) return false;
      const GeneratedKind kind = job->kind();
      const auto warm = warm_images_.find(job->source_hash());
      // A failure settles it only for its own job: another texture's encode can still succeed.
      const bool settles_warm = warm != warm_images_.end() && !warm->second.settled[kind] &&
                                !abandoned(job) &&
                                (job->id() == 0 || job->outcome().ok);
      if (settles_warm) {
        warm->second.settled[kind] = true;
        warm->second.done[kind] = job;
        warm_unsettled_.remove(WarmWork{job->source_hash(), kind});
      }
      if (job->id() == 0) {
        if (abandoned(job)) return true;
        bool used = settles_warm;
        // The hint can be gone while a texture still waits for this encode.
        for (auto it = live_basis_deferred_.begin(); it != live_basis_deferred_.end();) {
          if (it->kind != kind || textures.at(it->id).copy.hash != job->source_hash()) {
            ++it;
            continue;
          }
          it = settle_deferred(it, *job);
          used = true;
        }
        const auto &outcome = job->outcome();
        texture_delivery_note_basis_result(used && outcome.ok && outcome.body, !used, *job);
        return true;
      }
      const auto it = textures.find(job->id());
      if (it != textures.end() && it->second.generated[kind].job == job) {
        auto &texture = it->second;
        texture.generated[kind].job.reset();
        if (attach_basis(texture, it->first, *job)) ++attached;
        if (reconsider) consider_live_basis(texture);  // a stale version can still be eligible
        announce_astc(texture);
      } else if (job->outcome().error != "abandoned") {
        texture_delivery_note_basis_result(false, true, *job);
      }
      return true;
    });
  };
  collect(!rescan);
  if (rescan) {
    // Keep already deferred work in place; append newly eligible resident images in capture order.
    std::vector<std::uint32_t> ids;
    for (const auto &entry : textures) {
      if (std::any_of(std::begin(kGeneratedKinds), std::end(kGeneratedKinds), [&](GeneratedKind kind) {
            return basis_open(entry.second, kind, live_basis_config_);
          })) {
        ids.push_back(entry.first);
      }
    }
    std::sort(ids.begin(), ids.end());
    for (auto id : ids) {
      consider_live_basis(textures.at(id));
      announce_astc(textures.at(id));
    }
  }
  for (auto it = live_basis_unsettled_.begin(); it != live_basis_unsettled_.end();) {
    auto &texture = textures.at(*it);
    if (texture.job && !texture.job->done()) {
      ++it;
      continue;
    }
    it = live_basis_unsettled_.erase(it);
    settle(&texture);
    if (texture.job) continue;  // a mispredict stays with the decoded publication path
    if (live_basis_demand_.any() && resolve_pending(&texture)) ++epoch_;
    consider_live_basis(texture);
    announce_astc(texture);
  }
  const auto limit = static_cast<std::size_t>(2 * std::max(1, live_basis_config_.encode_workers));
  // Whether a job for this variant of this content is queued, running or not collected yet.
  const auto encoding = [&](const std::string &hash, GeneratedKind kind, bool warm_only) {
    return std::any_of(live_basis_jobs_.begin(), live_basis_jobs_.end(), [&](const BasisJobPtr &job) {
      return job->kind() == kind && job->source_hash() == hash && (!warm_only || job->id() == 0) && !abandoned(job);
    });
  };
  bool full = false;
  bool scene_waits = false;  // a texture still needs a job slot of its own
  for (auto it = live_basis_deferred_.begin(); it != live_basis_deferred_.end();) {
    const GeneratedKind kind = it->kind;
    auto &texture = textures.at(it->id);
    Generated &made = texture.generated[kind];
    const auto warm = warm_images_.find(texture.copy.hash);
    if (warm != warm_images_.end() && warm->second.done[kind]) {
      it = settle_deferred(it, *warm->second.done[kind]);
      continue;
    }
    if (encoding(texture.copy.hash, kind, warm == warm_images_.end())) {
      ++it;  // this encode is for its content too
      continue;
    }
    full = full || live_basis_jobs_.size() >= limit;
    if (full) {
      scene_waits = true;
      if (warm_images_.empty()) break;
      ++it;
      continue;
    }
    if (!submit_basis(texture, kind)) {
      if (!basis_running_ || basis_running_()) {
        full = true;  // the next callback tries again
        continue;
      }
      // The pool is gone. That is final for this content.
      made.result = BasisResult::Unavailable;
      it = live_basis_deferred_.erase(it);
      made.deferred.reset();
      announce_astc(texture);
      continue;
    }
    it = live_basis_deferred_.erase(it);
    made.deferred.reset();
    live_basis_jobs_.push_back(made.job);
  }
  for (auto it = warm_unsettled_.begin();
       !scene_waits && it != warm_unsettled_.end() && live_basis_jobs_.size() < limit;) {
    WarmImage &warm = warm_images_.at(it->hash);
    if (!live_basis_demand_.wants(warm.copy, it->kind) || encoding(it->hash, it->kind, false)) {
      ++it;
      continue;
    }
    const auto job = make_basis_job(0, 0, warm.copy, warm.bytes, it->kind);
    if (basis_submit_(job)) {
      texture_delivery_note_basis_submit();
      live_basis_jobs_.push_back(job);
      ++it;
    } else if (!basis_running_ || basis_running_()) {
      break;
    } else {
      warm.settled[it->kind] = true;
      it = warm_unsettled_.erase(it);
    }
  }
  // A completed lookup may be included in this frame. An unfinished lookup never holds it.
  collect(true);
  if (attached != 0) ++epoch_;
  return attached;
}

namespace {
// The size_override an image entry of this shape carries: the logical size when it differs from
// the payload's (width, height), else none (render-stream.md "Textures and variants").
bool carried_override(std::uint16_t ow, std::uint16_t oh, std::int64_t width, std::int64_t height) {
  return ow != 0 && (ow != width || oh != height);
}
}  // namespace

void Mirror::settle(Texture *texture) {
  // A mispredicted job stays pending, so the snapshot's resolve_captured() reports it.
  if (texture->job == nullptr || !texture->job->done() || texture->job->mispredict()) {
    return;
  }
  texture->job->fill(&texture->copy);
  texture->bytes = texture->job->bytes();
  texture->job.reset();
}

void Mirror::set_publish_pending(bool on) {
  std::lock_guard<std::mutex> lock(mutex_);
  publish_pending_ = on;
  pub_valid_ = false;  // HC4a: item-level entries read the pending set; rebuild
}

std::uint64_t Mirror::pending_published() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return pending_published_;
}

void Mirror::service_pending() {
  std::lock_guard<std::mutex> lock(mutex_);
  bool moved = false;
  // HC4b: a texture with a pending version is in tex_jobbed_ (the snapshot that carried it
  // pending put it there), and every snapshot revisits those.
  Mirror::ResMap<Texture>::Map &textures = textures_.unmarked();
  for (std::uint32_t id : tex_jobbed_) {
    const auto it = textures.find(id);
    if (it == textures.end() || it->second.pending_version == 0) {
      continue;
    }
    Texture &texture = it->second;
    settle(&texture);
    moved = resolve_pending(&texture) || moved;
  }
  if (moved) {
    ++epoch_;
  }
}

TextureEntry Mirror::wire_entry(const Texture &texture, bool canvas2d) {
  TextureEntry out;
  out.id = texture.id;
  out.kind = texture.kind;
  out.status = texture.status;
  out.version = texture.version;
  out.origin = texture.origin;  // G8r
  out.adopted_content = texture.adopted_content;
  if (texture.kind == TextureKind::Canvas) {
    // render-stream.md "Textures and variants" field table: a canvas entry carries no shape, but keeps its
    // {diffuse, filter, repeat} (and reason, if unsupported) while status isn't freed.
    if (texture.status != TextureStatus::Freed) {
      out.has_canvas = true;
      out.canvas.has_diffuse = texture.has_diffuse;
      out.canvas.diffuse = texture.diffuse_id;
      out.canvas.filter = texture.filter;
      out.canvas.repeat = texture.repeat;
      if (canvas2d) {
        out.canvas.has_maps = true;
        out.canvas.normal = texture.normal_id;
        out.canvas.specular = texture.specular_id;
        out.canvas.shading = texture.shading;
      }
      if (texture.status == TextureStatus::Unsupported) {
        out.has_reason = texture.has_reason;
        out.reason = texture.reason;
      }
    }
    return out;
  }
  if (texture.kind == TextureKind::Viewport || texture.kind == TextureKind::Proxy) {
    // render-stream.md "Non-root viewports": no shape, hash, format, payload or variants; the kind
    // key (a freed entry keeps its last value); an unsupported proxy's reason.
    out.viewport = texture.kind == TextureKind::Viewport ? texture.viewport_id : 0;
    out.has_target = texture.kind == TextureKind::Proxy && texture.has_target;
    out.target = out.has_target ? texture.target_id : 0;
    if (texture.status == TextureStatus::Unsupported) {
      out.has_reason = texture.has_reason;
      out.reason = texture.reason;
    }
    return out;
  }
  if (texture.status == TextureStatus::Freed || texture.kind != TextureKind::Image) {
    // render-stream.md "Textures and variants" field table: placeholders and tombstones carry no shape.
    // A placeholder that was updated is unsupported, and an unsupported entry states why.
    if (texture.status == TextureStatus::Unsupported) {
      out.has_reason = texture.has_reason;
      out.reason = texture.reason;
    }
    return out;
  }
  const PayloadCopy &copy = texture.copy;
  const char *format = image_format_name(copy.format);
  out.has_format = format != nullptr;
  out.format = format != nullptr ? format : "";
  out.width = static_cast<std::int32_t>(std::max<std::int64_t>(copy.width, 0));
  out.height = static_cast<std::int32_t>(std::max<std::int64_t>(copy.height, 0));
  out.mipmaps = copy.mipmaps_known && copy.mipmaps;
  if (texture.status == TextureStatus::Ok) {
    if (carried_override(texture.override_w, texture.override_h, out.width, out.height)) {
      out.size_override_w = texture.override_w;
      out.size_override_h = texture.override_h;
    }
    out.has_hash = true;
    out.hash = copy.hash;
    // G8t: a host decode names its source format; the
    // codec writes the key at /8 only, and D2 keeps a decode policy off every other version.
    const char *source = copy.source_format >= 0 ? image_format_name(copy.source_format) : nullptr;
    out.has_source_format = source != nullptr;
    out.source_format = source != nullptr ? source : "";
    out.payload_bytes = static_cast<std::uint64_t>(std::max<std::int64_t>(copy.payload_bytes, 0));
    // G8k9 (render-stream.md "Textures and variants"): the delivery seam's variants, written at /9
    // only. The seam offers nothing yet, so every entry stays `decoded` alone.
    VariantRequest request;
    request.id = texture.id;
    request.hash = copy.hash;
    request.format = out.format;
    request.width = out.width;
    request.height = out.height;
    request.mipmaps = out.mipmaps;
    request.version = texture.version;
    // G8kp: the hooked block bytes, when the hook kept them (a /9 passthrough stream).
    request.block.opacity_hash = copy.opacity_hash;
    request.block.opacity_payload_bytes = copy.opacity_payload_bytes;
    request.block.hash = copy.block_hash;
    request.block.format = copy.block_format;
    request.block.payload_bytes =
        static_cast<std::uint64_t>(std::max<std::int64_t>(copy.block_payload_bytes, 0));
    // Each once its lazy encode is attached (service_basis).
    for (const GeneratedKind kind : kGeneratedKinds) request.generated[kind] = texture.generated[kind].made;
    out.variants = texture_variants(request);
    out.pending_astc = texture.generated[GeneratedKind::Full].pending;
    out.pending_astc4096 = texture.generated[GeneratedKind::Reduced].pending;
  } else {
    out.has_reason = texture.has_reason;
    out.reason = texture.reason;
  }
  return out;
}

flipbooks::Image Mirror::flipbook_image(const PayloadCopy &copy, PayloadPtr bytes,
                                        std::int32_t width, std::int32_t height,
                                        std::uint64_t version, bool pending) {
  Texture texture;
  texture.origin = Origin::Adopted;
  texture.adopted_content = AdoptedContent::Current;
  texture.version = version;
  texture.copy = copy;
  if (width > 0 && height > 0 && width <= 65535 && height <= 65535) {
    texture.override_w = static_cast<std::uint16_t>(width);
    texture.override_h = static_cast<std::uint16_t>(height);
  }
  take_copy(copy, std::move(bytes), &texture.status, &texture.has_reason, &texture.reason, &texture.bytes);
  if (pending) {
    texture.reason = TextureReason::DeliveryPending;
  }
  flipbooks::Image image;
  image.entry = wire_entry(texture);
  if (texture.bytes) {
    image.payloads.set(texture.copy.hash, texture.bytes);
    for (const auto &variant : image.entry.variants) {
      if (variant.hash == copy.block_hash && copy.block_bytes) {
        image.payloads.set(variant.hash, copy.block_bytes);
      }
      if (variant.opacity_hash == copy.opacity_hash && copy.opacity_bytes) {
        image.payloads.set(variant.opacity_hash, copy.opacity_bytes);
      }
    }
  }
  return image;
}

std::uint32_t Mirror::flipbook_texture_id(std::uint64_t rid) const {
  std::lock_guard<std::mutex> lock(mutex_);
  const auto it = texture_by_rid_.find(rid);
  return it == texture_by_rid_.end() ? 0 : it->second;
}

bool Mirror::add_texture_rect(std::uint64_t rid, const Rect4 &rect, std::uint64_t texture,
                              bool tile, const Color4 &modulate, bool transpose,
                              std::uint64_t frame, bool known_only) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (known_only && texture != 0 && texture_by_rid_.count(texture) == 0) {
    return false;
  }
  static const char kOp[] = "canvas_item_add_texture_rect";
  if (dropped(kOp, frame)) {
    return true;
  }
  Item *item = item_for(rid, kOp, frame);
  if (item == nullptr) {
    return true;
  }
  // HC6: built in place (nothing from here to the end of the call has a side effect).
  Command *placed = emplace_command(item, frame);
  if (placed == nullptr) {
    return true;
  }
  Command &command = *placed;
  if (texture == 0 && canvas_texture_headless_) {
    command.kind = CommandKind::Unsupported;
    command.name = kOp;
    command.unsupported_reason = UnsupportedCmdReason::CanvasTextureHeadless;
  } else if (!texture_ref(texture, &command.has_tex, &command.tex)) {
    command.kind = CommandKind::Unsupported;
    command.name = kOp;
    command.unsupported_reason = UnsupportedCmdReason::UnknownTexture;
    note_command_recover(texture, *item, kOp, CommandKind::AddTextureRect,
                         item->state.commands.size() - 1);
  } else {
    note_proxy_use(command.tex, item->rid);  // VS2: an unresolved proxy gains a consumer
    command.kind = CommandKind::AddTextureRect;
    count_refs(command, true);
  }
  command.tile = tile;
  command.transpose = transpose;
  command.rect = rect;
  command.modulate = modulate;
  return true;
}

bool Mirror::add_texture_rect_region(std::uint64_t rid, const Rect4 &rect, std::uint64_t texture,
                                     const Rect4 &src, const Color4 &modulate, bool transpose,
                                     bool clip_uv, std::uint64_t frame, bool known_only) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (known_only && texture != 0 && texture_by_rid_.count(texture) == 0) {
    return false;
  }
  static const char kOp[] = "canvas_item_add_texture_rect_region";
  if (dropped(kOp, frame)) {
    return true;
  }
  Item *item = item_for(rid, kOp, frame);
  if (item == nullptr) {
    return true;
  }
  // HC6: built in place (nothing from here to the end of the call has a side effect).
  Command *placed = emplace_command(item, frame);
  if (placed == nullptr) {
    return true;
  }
  Command &command = *placed;
  if (texture == 0 && canvas_texture_headless_) {
    command.kind = CommandKind::Unsupported;
    command.name = kOp;
    command.unsupported_reason = UnsupportedCmdReason::CanvasTextureHeadless;
  } else if (!texture_ref(texture, &command.has_tex, &command.tex)) {
    command.kind = CommandKind::Unsupported;
    command.name = kOp;
    command.unsupported_reason = UnsupportedCmdReason::UnknownTexture;
    note_command_recover(texture, *item, kOp, CommandKind::AddTextureRectRegion,
                         item->state.commands.size() - 1);
  } else {
    note_proxy_use(command.tex, item->rid);  // VS2: an unresolved proxy gains a consumer
    command.kind = CommandKind::AddTextureRectRegion;
    count_refs(command, true);
  }
  command.transpose = transpose;
  command.clip_uv = clip_uv;
  command.rect = perturbed_glyph(rect, frame);
  command.src = src;
  command.modulate = modulate;
  return true;
}

bool Mirror::add_msdf_texture_rect_region(std::uint64_t rid, const Rect4 &rect,
                                          std::uint64_t texture, const Rect4 &src,
                                          const Color4 &modulate, std::int32_t outline_size,
                                          float px_range, float scale, std::uint64_t frame, bool known_only) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (known_only && texture != 0 && texture_by_rid_.count(texture) == 0) {
    return false;
  }
  static const char kOp[] = "canvas_item_add_msdf_texture_rect_region";
  if (dropped(kOp, frame)) {
    return true;
  }
  Item *item = item_for(rid, kOp, frame);
  if (item == nullptr) {
    return true;
  }
  // HC6: built in place (nothing from here to the end of the call has a side effect).
  Command *placed = emplace_command(item, frame);
  if (placed == nullptr) {
    return true;
  }
  Command &command = *placed;
  if (texture == 0 && canvas_texture_headless_) {
    command.kind = CommandKind::Unsupported;
    command.name = kOp;
    command.unsupported_reason = UnsupportedCmdReason::CanvasTextureHeadless;
  } else if (!texture_ref(texture, &command.has_tex, &command.tex)) {
    command.kind = CommandKind::Unsupported;
    command.name = kOp;
    command.unsupported_reason = UnsupportedCmdReason::UnknownTexture;
    note_command_recover(texture, *item, kOp, CommandKind::AddMsdfTextureRectRegion,
                         item->state.commands.size() - 1);
  } else {
    note_proxy_use(command.tex, item->rid);  // VS2: an unresolved proxy gains a consumer
    command.kind = CommandKind::AddMsdfTextureRectRegion;
    count_refs(command, true);
  }
  command.rect = perturbed_glyph(rect, frame);
  command.src = src;
  command.modulate = modulate;
  command.msdf_outline = outline_size;
  command.msdf_px_range = px_range;
  command.msdf_scale = scale;
  return true;
}

Rect4 Mirror::perturbed_glyph(const Rect4 &rect, std::uint64_t frame) const {
  Rect4 out = rect;
  if (perturb_glyph_frame_ != 0 && frame >= perturb_glyph_frame_) {
    out[0] += 0.25f;  // rect.x + 0.25, recorded only
  }
  return out;
}

// --- render-stream/4 immediate geometry (G5d) ----------------------------------------------

Point2 Mirror::perturbed_vertex(const Point2 &point, std::uint64_t frame) const {
  Point2 out = point;
  if (perturb_vertex_frame_ != 0 && frame >= perturb_vertex_frame_) {
    out[0] += 1.0f;  // First point's x + 1.0, recorded only
  }
  return out;
}

bool Mirror::geometry_texture(std::uint64_t texture, const char *op, const Item &item,
                              Command *command) {
  if (texture == 0 && canvas_texture_headless_ && canvas_texture_created_) {
    // D11: on a headless host that has created a canvas texture, RID() may be that texture.
    command->kind = CommandKind::Unsupported;
    command->name = op;
    command->unsupported_reason = UnsupportedCmdReason::CanvasTextureHeadless;
    return false;
  }
  if (!texture_ref(texture, &command->has_tex, &command->tex)) {
    note_command_recover(texture, item, op, command->kind, item.state.commands.size());
    command->kind = CommandKind::Unsupported;
    command->name = op;
    command->unsupported_reason = UnsupportedCmdReason::UnknownTexture;
    return false;
  }
  note_proxy_use(command->tex, item.rid);  // VS2: an unresolved proxy gains a consumer
  return true;
}

void Mirror::add_line(std::uint64_t rid, const Point2 &from, const Point2 &to, const Color4 &color,
                      float width, bool antialiased, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  Item *item = geometry_item(rid, "canvas_item_add_line", frame);
  if (item == nullptr) {
    return;
  }
  Command command;
  command.kind = CommandKind::AddLine;
  command.antialiased = antialiased;
  command.line_from = perturbed_vertex(from, frame);
  command.line_to = to;
  command.color = color;
  command.width = width;
  push_command(item, std::move(command), frame);
}

void Mirror::add_polyline(std::uint64_t rid, std::vector<Point2> points,
                          std::vector<Color4> colors, float width, bool antialiased,
                          bool multiline, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  Item *item = geometry_item(
      rid, multiline ? "canvas_item_add_multiline" : "canvas_item_add_polyline", frame);
  if (item == nullptr) {
    return;
  }
  Command command;
  command.kind = multiline ? CommandKind::AddMultiline : CommandKind::AddPolyline;
  command.antialiased = antialiased;
  command.width = width;
  command.points = std::move(points);
  if (!command.points.empty()) {
    command.points[0] = perturbed_vertex(command.points[0], frame);
  }
  command.colors = std::move(colors);
  push_command(item, std::move(command), frame);
}

void Mirror::add_circle(std::uint64_t rid, const Point2 &position, float radius,
                        const Color4 &color, bool antialiased, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  Item *item = geometry_item(rid, "canvas_item_add_circle", frame);
  if (item == nullptr) {
    return;
  }
  Command command;
  command.kind = CommandKind::AddCircle;
  command.antialiased = antialiased;
  command.circle_position = position;  // Q3c: add_circle is outside perturb-vertex's scope
  command.circle_radius = radius;
  command.color = color;
  push_command(item, std::move(command), frame);
}

void Mirror::add_primitive(std::uint64_t rid, std::vector<Point2> points,
                           std::vector<Color4> colors, std::vector<Point2> uvs,
                           std::uint64_t texture, bool polygon, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  const char *op = polygon ? "canvas_item_add_polygon" : "canvas_item_add_primitive";
  Item *item = geometry_item(rid, op, frame);
  if (item == nullptr) {
    return;
  }
  Command command;
  command.kind = polygon ? CommandKind::AddPolygon : CommandKind::AddPrimitive;
  command.points = std::move(points);
  if (!command.points.empty()) {
    command.points[0] = perturbed_vertex(command.points[0], frame);
  }
  command.colors = std::move(colors);
  command.uvs = std::move(uvs);
  geometry_texture(texture, op, *item, &command);
  push_command(item, std::move(command), frame);
}

void Mirror::add_triangle_array(std::uint64_t rid, std::vector<std::int32_t> indices,
                                std::vector<Point2> points, std::vector<Color4> colors,
                                std::vector<Point2> uvs, bool skinned, std::uint64_t texture,
                                std::int32_t count, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  static const char kOp[] = "canvas_item_add_triangle_array";
  Item *item = geometry_item(rid, kOp, frame);
  if (item == nullptr) {
    return;
  }
  Command command;
  command.kind = CommandKind::AddTriangleArray;
  if (skinned) {
    // D16: bones or weights make it skinned geometry, typed, not copied.
    command.kind = CommandKind::Unsupported;
    command.name = kOp;
    command.unsupported_reason = UnsupportedCmdReason::SkinnedGeometry;
  } else {
    command.indices = std::move(indices);
    command.points = std::move(points);
    if (!command.points.empty()) {
      command.points[0] = perturbed_vertex(command.points[0], frame);
    }
    command.colors = std::move(colors);
    command.uvs = std::move(uvs);
    command.triangle_count = count;
  }
  if (command.kind != CommandKind::Unsupported)
    geometry_texture(texture, kOp, *item, &command);
  push_command(item, std::move(command), frame);
}

void Mirror::add_nine_patch(std::uint64_t rid, const Rect4 &rect, const Rect4 &source,
                            std::uint64_t texture, const Point2 &margin_tl,
                            const Point2 &margin_br, std::int32_t x_axis, std::int32_t y_axis,
                            bool draw_center, const Color4 &modulate, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  static const char kOp[] = "canvas_item_add_nine_patch";
  Item *item = geometry_item(rid, kOp, frame);
  if (item == nullptr) {
    return;
  }
  static const AxisStretchMode kModes[] = {AxisStretchMode::Stretch, AxisStretchMode::Tile,
                                           AxisStretchMode::TileFit};
  Command command;
  command.kind = CommandKind::AddNinePatch;
  if (x_axis < 0 || x_axis > 2 || y_axis < 0 || y_axis > 2) {
    // RenderingServer::NinePatchAxisMode has three values; anything else has no wire spelling.
    command.kind = CommandKind::Unsupported;
    command.name = kOp;
    command.unsupported_reason = UnsupportedCmdReason::UnsupportedOp;
  } else {
    command.rect = rect;
    command.src = source;
    command.np_margin_tl = margin_tl;
    command.np_margin_br = margin_br;
    command.x_axis = kModes[x_axis];
    command.y_axis = kModes[y_axis];
    command.draw_center = draw_center;
    command.modulate = modulate;
  }
  if (command.kind != CommandKind::Unsupported)
    geometry_texture(texture, kOp, *item, &command);
  push_command(item, std::move(command), frame);
}

void Mirror::add_set_transform(std::uint64_t rid, const Xform &transform, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  Item *item = geometry_item(rid, "canvas_item_add_set_transform", frame);
  if (item == nullptr) {
    return;
  }
  // HC6: built in place (nothing from here to the end of the call has a side effect).
  Command *placed = emplace_command(item, frame);
  if (placed == nullptr) {
    return;
  }
  Command &command = *placed;
  command.kind = CommandKind::AddSetTransform;
  command.transform = transform;
}

void Mirror::add_clip_ignore(std::uint64_t rid, bool ignore, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  Item *item = geometry_item(rid, "canvas_item_add_clip_ignore", frame);
  if (item == nullptr) {
    return;
  }
  // HC6: built in place (nothing from here to the end of the call has a side effect).
  Command *placed = emplace_command(item, frame);
  if (placed == nullptr) {
    return;
  }
  Command &command = *placed;
  command.kind = CommandKind::AddClipIgnore;
  command.clip_ignore = ignore;
}

void Mirror::set_texture_filter(std::uint64_t rid, std::int32_t filter, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  static const char kOp[] = "canvas_item_set_default_texture_filter";
  if (dropped(kOp, frame)) {
    return;
  }
  Item *item = item_for(rid, kOp, frame);
  if (item == nullptr || filter < 0 ||
      filter > static_cast<std::int32_t>(Filter::LinearMipmapsAnisotropic)) {
    return;
  }
  item->state.texture_filter = static_cast<Filter>(filter);
}

void Mirror::set_texture_repeat(std::uint64_t rid, std::int32_t repeat, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  static const char kOp[] = "canvas_item_set_default_texture_repeat";
  if (dropped(kOp, frame)) {
    return;
  }
  Item *item = item_for(rid, kOp, frame);
  if (item == nullptr || repeat < 0 || repeat > static_cast<std::int32_t>(Repeat::Mirror)) {
    return;
  }
  item->state.texture_repeat = static_cast<Repeat>(repeat);
}

void Mirror::set_texture_defaults(Filter filter, Repeat repeat) {
  std::lock_guard<std::mutex> lock(mutex_);
  ++epoch_;
  if (filter != Filter::Default) {
    default_filter_ = filter;
  }
  if (repeat != Repeat::Default) {
    default_repeat_ = repeat;
  }
}

void Mirror::viewport_set_texture_filter(std::uint64_t viewport, std::int32_t filter,
                                         std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  static const char kOp[] = "viewport_set_default_canvas_item_texture_filter";
  if (dropped(kOp, frame)) {
    return;
  }
  ViewportRec *vp = nullptr;
  const int where = handler_viewport(viewport, kOp, frame, &vp);
  if (where != 0 && where != 1) {
    return;
  }
  if (filter <= 0 || filter > static_cast<std::int32_t>(Filter::LinearMipmapsAnisotropic)) {
    return;
  }
  (vp != nullptr ? vp->entry.default_texture_filter : default_filter_) = static_cast<Filter>(filter);
}

void Mirror::viewport_set_texture_repeat(std::uint64_t viewport, std::int32_t repeat,
                                         std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  static const char kOp[] = "viewport_set_default_canvas_item_texture_repeat";
  if (dropped(kOp, frame)) {
    return;
  }
  ViewportRec *vp = nullptr;
  const int where = handler_viewport(viewport, kOp, frame, &vp);
  if (where != 0 && where != 1) {
    return;
  }
  if (repeat <= 0 || repeat > static_cast<std::int32_t>(Repeat::Mirror)) {
    return;
  }
  (vp != nullptr ? vp->entry.default_texture_repeat : default_repeat_) = static_cast<Repeat>(repeat);
}

void Mirror::texture_2d_create(std::uint64_t rid, const PayloadCopy &copy, PayloadPtr bytes,
                               std::uint64_t frame, std::shared_ptr<TextureJob> job) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (rid == 0 || dropped_identity("texture_2d_create", frame)) {
    return;
  }
  const auto stale = texture_by_rid_.find(rid);
  if (stale != texture_by_rid_.end()) {
    retire_texture(stale->second);  // a recycled RID value: the old id is gone
  }
  Texture texture;
  texture.id = next_texture_id_++;
  texture.rid = rid;
  texture.kind = TextureKind::Image;
  texture.version = 1;
  texture.copy = copy;
  take_copy(copy, std::move(bytes), &texture.status, &texture.has_reason, &texture.reason,
            &texture.bytes, job != nullptr);
  if (texture.status == TextureStatus::Ok && job != nullptr) {
    texture.job = std::move(job);
  }
  if (hint_watch_ && texture.status == TextureStatus::Ok) {
    hint_watched_.push_back({texture.id, texture.job, texture.bytes});
  }
  consider_live_basis(texture);
  texture_by_rid_[rid] = texture.id;
  textures_.emplace(texture.id, std::move(texture));
}

void Mirror::set_hint_watch(bool on) {
  std::lock_guard<std::mutex> lock(mutex_);
  hint_watch_ = on;
  hint_watched_.clear();
  if (!on) {
    clear_warm_images();
    for (const auto &job : live_basis_jobs_) {
      if (job->id() == 0 && !warm_job_wanted(*job) && job->abandon()) ++live_basis_stats_.abandoned;
    }
  }
}

void Mirror::poll_hint_sources(std::vector<HintSource> *out) {
  std::lock_guard<std::mutex> lock(mutex_);
  std::size_t keep = 0;
  for (std::size_t i = 0; i < hint_watched_.size(); ++i) {
    HintWatch &w = hint_watched_[i];
    const Texture *texture = std::as_const(textures_).find(w.id);
    if (texture == nullptr || texture->rid == 0 || texture->kind != TextureKind::Image ||
        texture->status != TextureStatus::Ok || texture->updated) {
      continue;  // freed, retired, failed or updated: not the created content any more
    }
    // Still the created content: its own worker (pending or settled by a snapshot) or bytes.
    bool same = false;
    if (w.job != nullptr) {
      same = texture->job == w.job ||
             (w.job->done() && texture->job == nullptr && texture->bytes != nullptr &&
              texture->bytes == w.job->bytes());
    } else {
      same = texture->job == nullptr && texture->bytes != nullptr && texture->bytes == w.bytes;
    }
    if (!same) {
      continue;
    }
    if (w.job != nullptr && !w.job->done()) {
      hint_watched_[keep++] = std::move(w);  // not at rest yet
      continue;
    }
    if (w.job != nullptr && w.job->mispredict()) {
      continue;
    }
    Texture settled = *texture;  // a copy: the table is left as it is
    if (settled.job != nullptr) {
      settled.job->fill(&settled.copy);
      settled.bytes = settled.job->bytes();
      settled.job.reset();
    }
    if (settled.bytes == nullptr) {
      continue;
    }
    HintSource source = hint_source(settled);
    out->push_back(std::move(source));
  }
  hint_watched_.resize(keep);
}

Mirror::HintSource Mirror::hint_source(const Texture &settled) const {
  HintSource source;
  source.rid = settled.rid;
  source.entry = wire_entry(settled);
  source.body = settled.bytes;
  if (!settled.updated) source.hold = hint_hold(settled.copy);
  for (const GeneratedKind kind : kGeneratedKinds) {
    if (settled.generated[kind].result != BasisResult::Pending) source.hold.open[kind] = false;
  }
  variant_bodies_of(source.entry, settled.copy, settled.generated, [&](const auto &hash, const auto &body) {
                      source.variant_bodies.emplace_back(hash, body);
                    });
  return source;
}

GeneratedHold Mirror::hint_hold(const PayloadCopy &copy) const {
  const BasisConfig config = texture_delivery_basis_config();
  if (!texture_delivery_basis_enabled() || config.codec != GeneratedCodec::Astc || !basis_can_prepare_) {
    return {};
  }
  const char *format = image_format_name(copy.format);
  if (basis_decline(format != nullptr ? format : "", copy.width, copy.height, false, config.min_px) !=
      BasisResult::Pending) {
    return {};
  }
  GeneratedHold hold = BasisDemand::describe(copy);
  for (const GeneratedKind kind : kGeneratedKinds) {
    hold.open[kind] = generates_kind(config.codec, kind, copy.width, copy.height);
  }
  return hold;
}

bool Mirror::hint_moved(std::uint64_t rid, const std::string &hash, std::uint64_t version,
                        const GeneratedHold &hold, HintSource *out) const {
  if (!texture_delivery_basis_enabled() ||
      texture_delivery_basis_config().codec != GeneratedCodec::Astc) {
    return false;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  const auto it = texture_by_rid_.find(rid);
  const auto warm = warm_images_.find(hash);
  // The variant another encode of this content made, if any.
  const auto add_warm_variant = [&](Texture *image, GeneratedKind kind) {
    const BasisJobPtr &done = warm->second.done[kind];
    if (!done) return;
    const auto &outcome = done->outcome();
    if (outcome.ok && outcome.body && outcome.hash != hash) set_generated(&image->generated[kind], outcome);
  };
  if (it == texture_by_rid_.end()) {
    if (warm == warm_images_.end() ||
        std::none_of(std::begin(kGeneratedKinds), std::end(kGeneratedKinds), [&](GeneratedKind kind) {
          return hold.open[kind] && warm->second.settled[kind];
        })) {
      return false;
    }
    Texture image;
    image.kind = TextureKind::Image;
    image.status = TextureStatus::Ok;
    image.rid = rid;
    image.version = version;
    image.copy = warm->second.copy;
    image.bytes = warm->second.bytes;
    for (const GeneratedKind kind : kGeneratedKinds) {
      if (!warm->second.settled[kind]) continue;
      image.generated[kind].result = BasisResult::Unavailable;  // settled, whichever way
      add_warm_variant(&image, kind);
    }
    *out = hint_source(image);
    return true;
  }
  const Texture *texture = textures_.find(it->second);
  if (texture == nullptr || texture->kind != TextureKind::Image || texture->status != TextureStatus::Ok ||
      (texture->version == version &&
       std::none_of(std::begin(kGeneratedKinds), std::end(kGeneratedKinds), [&](GeneratedKind kind) {
         return hold.open[kind] && texture->generated[kind].result != BasisResult::Pending;
       }))) {
    return false;
  }
  Texture settled = *texture;  // a copy: the table is left as it is
  settle(&settled);            // texture_hash() also reads a finished job this callback has not taken in
  if (settled.job || !settled.bytes || settled.copy.hash != hash) return false;
  for (const GeneratedKind kind : kGeneratedKinds) {
    Generated &made = settled.generated[kind];
    if (made.result == BasisResult::Pending || !made.made.hash.empty() || warm == warm_images_.end()) {
      continue;
    }
    // This texture ended without the variant, but another encode of its content can still make one.
    // An earlier refresh may have closed the hold with that variant: the hint keeps it.
    if (warm->second.settled[kind]) {
      add_warm_variant(&settled, kind);
    } else if (hold.open[kind]) {
      made.result = BasisResult::Pending;
    }
  }
  HintSource now = hint_source(settled);
  if (now.entry.version == version && now.hold == hold) return false;
  *out = std::move(now);
  return true;
}

int Mirror::texture_hash(std::uint64_t rid, std::string *hash) const {
  std::lock_guard<std::mutex> lock(mutex_);
  hash->clear();
  const auto it = texture_by_rid_.find(rid);
  if (it == texture_by_rid_.end()) {
    return 0;
  }
  const Texture *texture = textures_.find(it->second);
  if (texture == nullptr || texture->kind != TextureKind::Image ||
      texture->status != TextureStatus::Ok) {
    return texture == nullptr ? 0 : 2;
  }
  if (texture->job == nullptr) {
    *hash = texture->copy.hash;
  } else if (texture->job->done() && !texture->job->mispredict()) {
    *hash = texture->job->actual().hash;
  }
  return 1;
}

rs2::TextureEntry Mirror::ok_image_entry(const PayloadCopy &copy,
                                         std::vector<std::pair<std::string, PayloadPtr>> *bodies) {
  Texture texture;
  texture.kind = TextureKind::Image;
  texture.status = TextureStatus::Ok;
  texture.copy = copy;
  rs2::TextureEntry entry = wire_entry(texture);
  if (bodies != nullptr) {
    variant_bodies_of(entry, copy, texture.generated, [&](const auto &hash, const auto &body) {
      bodies->emplace_back(hash, body);
    });
  }
  return entry;
}

RecoverInfo Mirror::texture_adopt(std::uint64_t rid, const PayloadCopy &copy, PayloadPtr bytes,
                           AdoptedContent content, std::uint64_t frame,
                           std::shared_ptr<TextureJob> job) {
  (void)frame;
  std::lock_guard<std::mutex> lock(mutex_);
  if (rid == 0 || texture_by_rid_.count(rid) != 0) {
    return {};  // adoption only ever names a RID the table does not hold
  }
  ++epoch_;
  Texture texture;
  texture.id = next_texture_id_++;
  texture.rid = rid;
  texture.kind = TextureKind::Image;
  texture.version = 1;
  texture.origin = Origin::Adopted;
  texture.adopted_content = content == AdoptedContent::None ? AdoptedContent::Creation : content;
  texture.copy = copy;
  take_copy(copy, std::move(bytes), &texture.status, &texture.has_reason, &texture.reason,
            &texture.bytes, job != nullptr);
  if (texture.status == TextureStatus::Ok && job != nullptr) {
    texture.job = std::move(job);
  }
  consider_live_basis(texture);
  texture_by_rid_[rid] = texture.id;
  const auto id = texture.id;
  textures_.emplace(texture.id, std::move(texture));
  if (!recover_index_.empty() || !staged_recover_index_.empty())
    return resolve_recover_locked(rid, RecoverBy::Adopt);
  return {id, 0, 0, false};
}

bool Mirror::knows_texture(std::uint64_t rid) const {
  std::lock_guard<std::mutex> lock(mutex_);
  return texture_by_rid_.count(rid) != 0;
}

bool Mirror::knows_item(std::uint64_t rid) const {
  std::lock_guard<std::mutex> lock(mutex_);
  return item_by_rid_.count(rid) != 0;
}

bool Mirror::knows_mesh(std::uint64_t rid) const {
  std::lock_guard<std::mutex> lock(mutex_);
  return mesh_by_rid_.count(rid) != 0;
}

void Mirror::texture_2d_placeholder_create(std::uint64_t rid, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (rid == 0 || dropped_identity("texture_2d_placeholder_create", frame)) {
    return;
  }
  const auto stale = texture_by_rid_.find(rid);
  if (stale != texture_by_rid_.end()) {
    retire_texture(stale->second);
  }
  Texture texture;
  texture.id = next_texture_id_++;
  texture.rid = rid;
  texture.kind = TextureKind::Placeholder;
  texture.status = TextureStatus::Ok;
  texture.version = 1;
  texture_by_rid_[rid] = texture.id;
  textures_.emplace(texture.id, std::move(texture));
}

void Mirror::adopt_placeholder(std::uint64_t rid, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  (void)frame;
  if (!viewports_live_ || rid == 0 || texture_by_rid_.count(rid) != 0) {
    return;
  }
  ++epoch_;
  Texture texture;
  texture.id = next_texture_id_++;
  texture.rid = rid;
  texture.kind = TextureKind::Placeholder;
  texture.status = TextureStatus::Ok;
  texture.version = 1;
  texture.origin = Origin::Adopted;
  texture.adopted_content = AdoptedContent::Current;
  texture_by_rid_[rid] = texture.id;
  textures_.emplace(texture.id, std::move(texture));
}

void Mirror::texture_2d_update(std::uint64_t rid, const PayloadCopy &copy, PayloadPtr bytes,
                               int layer, std::uint64_t frame, std::shared_ptr<TextureJob> job) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (omit_op_matches("texture_2d_update", frame)) {
    ++stats_.dropped_omit_op;
    return;
  }
  Texture *texture = find_texture(rid);
  if (texture == nullptr) {
    // An update to a texture the capture never saw created changes nothing the stream shows.
    ++stats_.texture_update_unknown;
    return;
  }
  if (texture->kind == TextureKind::Proxy) {
    return;  // VS2: a proxy has no content of its own (the dummy and GLES3 keep the target's)
  }
  ++epoch_;
  texture->version += 1;
  // G8kw: the shape compared below is the hook's (predicted) one, never the worker's content, so
  // a pending previous copy decides exactly as a finished one; its own job is superseded.
  texture->job.reset();
  // G8ku (D6, D12(a)): the content changed, so its variants reset, and an updated texture never
  // gets a Basis variant again (an encode still running is discarded when it finishes).
  reset_basis(texture);
  texture->updated = true;
  if (layer != 0) {
    texture->status = TextureStatus::Unsupported;
    texture->has_reason = true;
    texture->reason = TextureReason::LayeredUpdate;
    texture->bytes.reset();
  } else if (texture->kind != TextureKind::Image || !same_shape(texture->copy, copy)) {
    texture->status = TextureStatus::Unsupported;
    texture->has_reason = true;
    texture->reason = TextureReason::UpdateShapeMismatch;
    texture->bytes.reset();
  } else {
    texture->copy = copy;
    // G8r: an accepted update replaces the whole content (layer 0, same shape), so an adopted
    // entry's bytes are the hooks' from here on.
    if (texture->origin == Origin::Adopted) {
      texture->adopted_content = AdoptedContent::Current;
    }
    take_copy(copy, std::move(bytes), &texture->status, &texture->has_reason, &texture->reason,
              &texture->bytes, job != nullptr);
    if (texture->status == TextureStatus::Ok && job != nullptr) {
      texture->job = std::move(job);
    }
    consider_live_basis(*texture);
  }
}

void Mirror::copy_texture_content(Texture *t, const Texture *b) {
  t->kind = b->kind;
  t->status = b->status;
  t->has_reason = b->has_reason;
  t->reason = b->reason;
  t->copy = b->copy;
  t->bytes = b->bytes;
  t->job = b->job;
  // The content's pending encode and attached variants move with it.
  t->updated = b->updated;
  for (const GeneratedKind kind : kGeneratedKinds) {
    const Generated &from = b->generated[kind];
    Generated &to = t->generated[kind];  // keeps its own place in the queue and its published name
    to.job = from.job;
    to.made = from.made;
    to.bytes = from.bytes;
    to.opacity = from.opacity;
    to.result = from.result;
  }
  t->astc_held = {};
  t->override_w = b->override_w;  // GLES3's texture_replace copies the whole struct
  t->override_h = b->override_h;
}

void Mirror::texture_set_size_override(std::uint64_t rid, std::int32_t width,
                                       std::int32_t height, std::uint64_t frame, bool bump) {
  (void)frame;
  std::lock_guard<std::mutex> lock(mutex_);
  if (width < 1 || width > 16384 || height < 1 || height > 16384) {
    return;
  }
  const auto it = texture_by_rid_.find(rid);
  if (it == texture_by_rid_.end()) {
    return;
  }
  const Texture *seen = std::as_const(textures_).find(it->second);
  if (seen == nullptr || seen->kind != TextureKind::Image ||
      (seen->override_w == width && seen->override_h == height)) {
    return;
  }
  Texture *texture = textures_.mut(it->second);  // HC4b: marks
  const bool before = carried_override(texture->override_w, texture->override_h,
                                       texture->copy.width, texture->copy.height);
  const std::uint16_t old_w = texture->override_w;
  const std::uint16_t old_h = texture->override_h;
  texture->override_w = static_cast<std::uint16_t>(width);
  texture->override_h = static_cast<std::uint16_t>(height);
  const bool after = carried_override(texture->override_w, texture->override_h,
                                      texture->copy.width, texture->copy.height);
  if (bump && (before != after ||
               (after && (old_w != texture->override_w || old_h != texture->override_h)))) {
    ++epoch_;
    texture->version += 1;  // the entry's size_override changed
    if (live_basis_only_) {
      bool requeue = false;
      for (Generated &made : texture->generated) {
        if (!made.job) continue;
        invalidate_generated(made);
        made.job.reset();
        requeue = true;
      }
      if (requeue) consider_live_basis(*texture);
    }
  }
}

bool Mirror::texture_replace_recover(std::uint64_t t_rid, std::uint64_t b_rid,
                                     std::uint64_t frame, RecoverInfo *out, bool image_only) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (t_rid == b_rid || omit_op_matches("texture_replace", frame) ||
      texture_by_rid_.count(t_rid) != 0) return false;
  const Texture *b = find_texture(b_rid);
  if (b == nullptr || b->kind == TextureKind::Proxy) return false;  // GLES3 refuses a proxy
  if (image_only && (b->kind != TextureKind::Image || b->status != TextureStatus::Ok)) return false;
  // The engine refuses these as a target; a refused texture, the other path, is none of them.
  if (image_only && (t_rid == 0 || canvas_by_rid_.find(t_rid) != canvas_by_rid_.end() ||
                     viewport_by_rid_.count(t_rid) != 0))
    return false;
  Texture t;
  t.id = next_texture_id_++;
  t.rid = t_rid;
  t.version = 1;
  t.origin = Origin::Adopted;
  t.adopted_content =
      b->origin == Origin::Adopted ? b->adopted_content : AdoptedContent::Current;
  copy_texture_content(&t, b);
  if (live_basis_only_) {
    for (Generated &made : t.generated) made.job.reset();  // an unfinished job still belongs to the old id
    consider_live_basis(t);
  }
  ++epoch_;
  const auto b_id = b->id;
  const bool creation = t.adopted_content == AdoptedContent::Creation;
  texture_by_rid_[t_rid] = t.id;
  const std::uint32_t t_id = t.id;
  // t names nothing: the copied content brings no diffuse, and a proxy was refused above.
  textures_.emplace(t.id, std::move(t));
  forget_map_rid(b_rid);  // the engine frees `b`; a map naming it falls back to the default
  global_texture_gone(b_rid);
  for (auto &entry : textures_.unmarked()) {  // VS2: b's proxies now alias t (texture_storage.cpp)
    Texture &proxy = entry.second;
    if (proxy.kind == TextureKind::Proxy && proxy.status == TextureStatus::Ok &&
        proxy.has_target && proxy.target_id == b_id) {
      textures_.mark(entry.first, &proxy);
      count_refs(proxy, false);
      proxy.target_id = t_id;
      count_refs(proxy, true);
      ++proxy.version;
    }
  }
  retire_texture(b_id);
  *out = resolve_recover_locked(t_rid, RecoverBy::Replace);
  out->declared_creation = creation;
  return true;
}

void Mirror::texture_replace(std::uint64_t t_rid, std::uint64_t b_rid, std::uint64_t frame) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (omit_op_matches("texture_replace", frame)) {
    ++stats_.dropped_omit_op;
    return;
  }
  if (t_rid == b_rid) {
    return;  // a no-op in the engine (texture_storage.cpp:1402-1404)
  }
  Texture *t = find_texture(t_rid);
  Texture *b = find_texture(b_rid);
  if (t == nullptr && b == nullptr) {
    global_texture_gone(b_rid);
    return;
  }
  if ((t != nullptr && t->kind == TextureKind::Proxy) ||
      (b != nullptr && b->kind == TextureKind::Proxy)) {
    return;  // VS2: GLES3 refuses to replace a proxy or by a proxy (texture_storage.cpp)
  }
  ++epoch_;
  global_texture_gone(b_rid);  // the engine frees `b`, known here or not
  if (t != nullptr) {
    t->version += 1;
    if (b != nullptr) {
      invalidate_live_basis(*t);
      count_refs(*t, false);  // the copied kind decides whether t's channels count
      copy_texture_content(t, b);
      count_refs(*t, true);
      if (live_basis_only_) {
        for (Generated &made : t->generated) made.job.reset();
        consider_live_basis(*t);
      }
      // G8r: t's content is now b's; an adopted t keeps origin and inherits b's trust.
      if (t->origin == Origin::Adopted) {
        t->adopted_content =
            b->origin == Origin::Adopted ? b->adopted_content : AdoptedContent::Current;
      }
    } else {
      t->status = TextureStatus::Unsupported;
      t->has_reason = true;
      t->reason = TextureReason::UnknownTexture;
      t->bytes.reset();
      t->job.reset();
      reset_basis(t);
    }
  }
  if (t != nullptr && b != nullptr) {
    // VS2: the storage redirects b's proxies to t (texture_storage.cpp:1430-1432).
    const std::uint32_t b_id = b->id;
    const std::uint32_t t_id = t->id;
    for (auto &entry : textures_.unmarked()) {
      Texture &proxy = entry.second;
      if (proxy.kind == TextureKind::Proxy && proxy.status == TextureStatus::Ok &&
          proxy.has_target && proxy.target_id == b_id) {
        textures_.mark(entry.first, &proxy);
        count_refs(proxy, false);
        proxy.target_id = t_id;
        count_refs(proxy, true);
        ++proxy.version;
      }
    }
  }
  if (b != nullptr) {
    // The storage frees the by-texture itself (texture_storage.cpp:1434): its id leaves the
    // table (or stays as a tombstone while a command still names it).
    forget_map_rid(b_rid);
    retire_texture(b->id);
  }
}

// Retain pending commands' original arguments in the command list. A clear invalidates
// positions from the previous recording.
void Mirror::note_command_recover(std::uint64_t rid, const Item &item, const char *op,
                                  CommandKind restore, std::size_t index) {
  note_recover_locked(rid, {item.state.id, 1, op, index, item.command_generation, restore});
}

}  // namespace rs
}  // namespace grc

// Post-publication preview work. All state and handoffs belong to the snapshot thread;
// immutable jobs alone cross onto the lazy, low-priority worker.
#ifndef GRC_RS_TEXTURE_PREVIEW_PRODUCER_H
#define GRC_RS_TEXTURE_PREVIEW_PRODUCER_H
#include "rs_texture_preview_demand.h"
#include "rs_texture_worker.h"
#include "rs_texture_cache.h"
#include <functional>
#include <map>
#include <set>

namespace grc::rs {
class TexturePreviewProducer {
 public:
  // Check the current version/hash; bind version-zero hint sources before submitting a job.
  using Current = std::function<bool(PreviewSource &)>;
  using Offer = std::function<bool(const PreviewKey &, const TexturePreview &)>;
  using Log = std::function<void(const std::string &)>;
  // The test submitter holds closures until explicitly released; production uses its own pool.
  using Submit = std::function<bool(std::function<void()>)>;
  explicit TexturePreviewProducer(TextureCache *cache, Submit submit = {});
  ~TexturePreviewProducer();
  void service_previews(std::uint64_t frame, std::uint64_t epoch,
      const std::function<const PreviewDemand &()> &demand, const Current &current,
      const Offer &offer, PreviewCounters *counters, const Log &log = {}, std::uint64_t publication_epoch = 0);
  void discard_queued();
  void stop();
  bool started() const { return started_; }
  std::size_t cached() const { return cache_.size(); }
 private:
  struct Result { PreviewKey key; PreviewSource source; TexturePreview preview; bool hit = false, failed = false; std::uint64_t us = 0; };
  struct Job {
    std::map<PreviewKey, PreviewSource> sources;
    std::vector<Result> results;
    std::atomic<bool> done{false};
  };
  void compute(const std::shared_ptr<Job> &job);
  TextureCache *persistent_;
  Submit submit_;
  TextureWorkerPool pool_{"grc-prev"};
  bool started_ = false;
  bool publication_deferred_ = false;
  bool retry_on_publication_ = false;
  std::uint64_t epoch_ = 0;
  std::uint64_t publication_epoch_ = 0;
  std::uint64_t retained_revision_ = 0;
  // Requests whose outcome can change while the demand stays the same. Any other request of an
  // unchanged demand is in a job, delivered or terminal.
  std::set<PreviewKey> revisit_;
  std::map<PreviewKey, TexturePreview> cache_;
  // A failed source is terminal until its identity changes or its hash leaves demand.
  using SourceIdentity = std::tuple<std::uint32_t, std::uint64_t, std::uint64_t>;
  std::map<PreviewKey, std::set<SourceIdentity>> failed_;
  std::vector<std::shared_ptr<Job>> jobs_;
  std::set<PreviewKey> pending_;  // every key of `jobs_`; a key is in one job at most
};
}  // namespace grc::rs
#endif

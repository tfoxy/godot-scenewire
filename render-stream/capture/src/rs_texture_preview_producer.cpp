#include "rs_texture_preview_producer.h"
#include "rs_payload_recipe.h"
#include "rs_payload_rest.h"
#include "rs_texture_payload.h"
#include "rs_sha256.h"
#include "rs_texture_source.h"
#include <algorithm>
#include <chrono>
#include <cstring>

namespace grc::rs {
namespace {
std::uint32_t u32(const std::uint8_t *p) {
  return std::uint32_t(p[0]) | (std::uint32_t(p[1]) << 8) | (std::uint32_t(p[2]) << 16) | (std::uint32_t(p[3]) << 24);
}
void put(std::vector<std::uint8_t> *v, std::uint32_t n) {
  for (unsigned i = 0; i < 4; ++i) v->push_back(std::uint8_t(n >> (8 * i)));
}
std::string region_name(const rs2::PreviewRegion &region) {
  if (!region) return "page";
  const auto &r = *region;
  return "[" + std::to_string(r[0]) + "," + std::to_string(r[1]) + "," + std::to_string(r[2]) + "," + std::to_string(r[3]) + "]";
}
// Keys of one hash are adjacent, so each hash is looked up once.
template <typename T>
void evict_unretained(std::map<PreviewKey, T> *entries, const std::set<std::string> &retained) {
  const std::string *hash = nullptr;
  bool keep = false;
  for (auto it = entries->begin(); it != entries->end();) {
    if (!hash || *hash != it->first.hash) keep = retained.count(it->first.hash) != 0;
    if (keep) { hash = &it->first.hash; ++it; }
    else { hash = nullptr; it = entries->erase(it); }
  }
}
// A GRT1 payload whose first `pixels` bytes of level data (and all before them) are readable.
IdentityFront inflate_front(const PayloadPtr &source, std::uint64_t pixels) {
  const PayloadPtr body = materialized(source);  // on this worker when it is held as a recipe
  // Stopping a little before the end saves nothing: such a body is inflated in one piece.
  constexpr std::uint64_t kWorthwhile = 64u << 10;
  const std::uint64_t total = body ? body->identity_size() : 0;
  if (pixels >= total || total - pixels < kWorthwhile) {
    const auto whole = identity_of(body, InflateSite::Preview);
    return whole ? IdentityFront{whole, whole->data(), whole->size(), whole->size()} : IdentityFront{};
  }
  return identity_front(body, InflateSite::Preview, [&](const std::uint8_t *data, std::size_t ready) {
    if (ready < 16) return std::size_t(16);
    const std::uint64_t meta = u32(data + 8);
    if (std::memcmp(data, kPayloadMagic, 8) != 0 || meta + 16 > total) return ready;  // refused by the caller
    if (ready < meta + 16) return std::size_t(meta + 16);
    return std::size_t(std::min(total, meta + 16 + pixels));
  });
}
// The page preview the texture's own worker made, if any.
const TexturePreview *made_preview(const PreviewKey &key, const PreviewSource &source) {
  if (key.region || !source.body || !source.body->decoded_from) return nullptr;
  const auto &previews = source.body->decoded_from->previews;
  return previews ? previews->find(key.size) : nullptr;
}
// Reductions of a decoded texture from its block body: each run of rows some key reads is decoded
// once, when the first key of the run is computed.
class BlockRows {
 public:
  explicit BlockRows(const PayloadPtr &body) {
    if (!body || !body->decoded_from) return;
    shape_ = body->decoded_from->shape;
    if (block_strip_bytes(shape_.block_format) != 0) block_ = body->decoded_from->block.lock();
  }
  void want(const rs2::PreviewRegion &box) {
    if (!block_) return;
    const auto [begin, end] = rows(box);
    if (begin < end && end <= shape_.height) runs_.push_back({begin / 4 * 4, end, {}, false});
  }
  void merge() {
    std::sort(runs_.begin(), runs_.end(), [](const Run &a, const Run &b) { return a.begin < b.begin; });
    std::vector<Run> merged;
    for (Run &run : runs_) {
      if (!merged.empty() && run.begin <= (merged.back().end + 3) / 4 * 4) {
        merged.back().end = std::max(merged.back().end, run.end);
      } else merged.push_back(std::move(run));
    }
    runs_ = std::move(merged);
  }
  bool reduce(const PreviewSource &s, std::uint32_t size, rs2::PreviewRegion box, TexturePreview *out) {
    if (s.width != shape_.width || s.height != shape_.height ||
        image_format_from_name(s.format) != shape_.format) return false;
    const auto [begin, end] = rows(box);
    for (Run &run : runs_) {
      if (begin < run.begin || end > run.end) continue;
      if (!run.tried) {
        run.tried = true;
        run.strip = decode_rows(block_, shape_, run.begin, run.end);
      }
      if (!run.strip.pixels.data) return false;
      if (box) (*box)[1] -= run.strip.first;
      return texture_preview(run.strip.pixels.data, run.strip.pixels.size, shape_.format, shape_.width,
                             run.strip.count, size, box, out);
    }
    return false;
  }
 private:
  struct Run { std::uint32_t begin = 0, end = 0; RowStrip strip; bool tried = false; };
  std::pair<std::uint32_t, std::uint32_t> rows(const rs2::PreviewRegion &box) const {
    return box ? std::pair{(*box)[1], (*box)[1] + (*box)[3]} : std::pair{0u, shape_.height};
  }
  DecodedShape shape_;
  PayloadPtr block_;
  std::vector<Run> runs_;
};
CacheKey persistent_key(const PreviewKey &k) { return {k.hash, "preview", "b1/" + std::to_string(k.size)}; }
}
TexturePreviewProducer::TexturePreviewProducer(TextureCache *cache, Submit submit)
    : persistent_(cache), submit_(std::move(submit)) {}
TexturePreviewProducer::~TexturePreviewProducer() { stop(); }
void TexturePreviewProducer::discard_queued() { pool_.discard_queued(); }
void TexturePreviewProducer::stop() { pool_.stop(); }

void TexturePreviewProducer::compute(const std::shared_ptr<Job> &job) {
  IdentityFront source;
  std::size_t offset = 0;
  bool tried = false;
  std::optional<BlockRows> blocks;
  const auto box_of = [](const PreviewKey &key, const PreviewSource &s) {
    return preview_physical_region(key.region, s.logical_width, s.logical_height, s.width, s.height);
  };
  for (auto at = job->sources.begin(); at != job->sources.end(); ++at) {
    const auto &[key, published] = *at;
    const auto start = std::chrono::steady_clock::now();
    Result result; result.key = key; result.source = published;
    if (!key.region && persistent_ && persistent_->enabled()) {
      std::vector<std::uint8_t> bytes; std::string hash;
      if (persistent_->get(persistent_key(key), &bytes, &hash) == CacheResult::Hit && bytes.size() >= 8) {
        const auto w = u32(bytes.data()), h = u32(bytes.data() + 4);
        if (w && h && w <= key.size && h <= key.size && bytes.size() == 8 + std::size_t(w) * h * 4) {
          result.preview = {w, h, {bytes.begin() + 8, bytes.end()}};
          result.hit = true;
        }
      }
    }
    const auto box = box_of(key, published);
    bool reduced = false;
    if (!result.hit) {
      if (const TexturePreview *made = made_preview(key, published)) {
        result.preview = *made;
        reduced = true;
      } else {
        if (!blocks) {
          blocks.emplace(published.body);
          for (auto rest = at; rest != job->sources.end(); ++rest) {
            if (!made_preview(rest->first, rest->second)) blocks->want(box_of(rest->first, rest->second));
          }
          blocks->merge();
        }
        reduced = blocks->reduce(published, key.size, box, &result.preview);
      }
    }
    if (!result.hit) {
      if (!reduced && !tried) {
        tried = true;
        // The pixels this key and every later one read; the earlier ones were served.
        std::uint64_t pixels = 0;
        for (auto rest = at; rest != job->sources.end(); ++rest) {
          const auto &s = rest->second;
          pixels = std::max(pixels, texture_preview_extent(image_format_from_name(s.format),
              s.width, s.height, box_of(rest->first, s)));
        }
        source = inflate_front(published.body, pixels);
        if (source.hold && source.size >= 16 && std::memcmp(source.data, kPayloadMagic, 8) == 0) {
          const std::uint64_t meta = u32(source.data + 8);
          if (meta + 16 <= source.size) {
            offset = std::size_t(meta + 16);
            if (u32(source.data + meta + 12) != source.size - offset) source = {};
          } else source = {};
        } else source = {};
      }
      const auto &s = published;
      if (!reduced && (!source.hold || !texture_preview(source.data + offset, source.size - offset,
          image_format_from_name(s.format), s.width, s.height, key.size, box, &result.preview))) result.failed = true;
      if (!result.failed && !key.region && persistent_ && persistent_->enabled()) {
        std::vector<std::uint8_t> bytes;
        put(&bytes, result.preview.width); put(&bytes, result.preview.height);
        bytes.insert(bytes.end(), result.preview.rgba.begin(), result.preview.rgba.end());
        persistent_->put(persistent_key(key), grc::sha256_hex(bytes.data(), bytes.size()), bytes.data(), bytes.size(), "grt");
      }
    }
    result.us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count();
    job->results.push_back(std::move(result));
  }
  job->done.store(true, std::memory_order_release);
}

void TexturePreviewProducer::service_previews(std::uint64_t frame, std::uint64_t epoch,
    const std::function<const PreviewDemand &()> &get_demand, const Current &current,
    const Offer &offer, PreviewCounters *counters, const Log &log, std::uint64_t publication_epoch) {
  bool ready = false;
  for (const auto &job : jobs_) if (job->done.load(std::memory_order_acquire)) { ready = true; break; }
  const bool retry_due = retry_on_publication_ && publication_epoch != publication_epoch_;
  if (epoch == epoch_ && !ready && !publication_deferred_ && !retry_due) return;
  publication_deferred_ = false;
  retry_on_publication_ = false;
  const bool demand_changed = epoch != epoch_;
  epoch_ = epoch;
  publication_epoch_ = publication_epoch;
  const auto &demand = get_demand();
  auto visit = std::move(revisit_);
  revisit_.clear();
  if (!demand.retained_revision || demand.retained_revision != retained_revision_) {
    evict_unretained(&cache_, demand.retained);
    evict_unretained(&failed_, demand.retained);
    retained_revision_ = demand.retained_revision;
  }
  const auto retry = [&](const PreviewKey &key) {
    retry_on_publication_ = true;
    revisit_.insert(key);
  };
  std::set<PreviewKey> completed;
  for (auto it = jobs_.begin(); it != jobs_.end();) {
    const auto &job = *it;
    if (!job->done.load(std::memory_order_acquire)) { ++it; continue; }
    for (const auto &entry : job->sources) pending_.erase(entry.first);
    counters->pending_updates += job->sources.size();
    for (auto &r : job->results) {
      if (!demand_changed) visit.insert(r.key);
      const bool valid = current(r.source);
      if (r.failed) {
        if (valid && demand.retained.count(r.key.hash))
          failed_[r.key].emplace(r.source.id, r.source.rid, r.source.version);
        else ++counters->stale_dropped;
        continue;
      }
      if (r.hit) ++counters->cache_hits; else ++counters->computed;
      counters->compute_us.push_back(r.us);
      if (!valid || !demand.retained.count(r.key.hash)) { ++counters->stale_dropped; continue; }
      completed.insert(r.key);
      cache_[r.key] = std::move(r.preview);
      if (demand.requests.count(r.key)) {
        if (!offer(r.key, cache_.at(r.key))) retry(r.key);
        else if (log) log("preview: hash=" + r.key.hash + " region=" + region_name(r.key.region) +
            " size=" + std::to_string(r.key.size) + " compute_ms=" + std::to_string(r.us / 1000.) +
            " publication_frames=" + std::to_string(frame - r.source.published_frame));
      }
    }
    it = jobs_.erase(it);
  }
  std::map<std::string, std::shared_ptr<Job>> batches;
  const auto examine = [&](const PreviewKey &key, const std::vector<PreviewSource> &candidates) {
    ++counters->requests_examined;
    if (!demand.retained.count(key.hash) || completed.count(key) || pending_.count(key)) return;
    PreviewSource source;
    bool found = false;
    for (const auto &published : candidates) {
      if (!texture_preview_format_supported(image_format_from_name(published.format))) continue;
      if (published.published_frame >= frame) {
        // Revisit publication-frame demand on the next snapshot even at the same epoch.
        publication_deferred_ = true;
        revisit_.insert(key);
        continue;
      }
      auto candidate = published;
      if (!current(candidate)) {
        // The mirror may make a version-zero hint current again without changing its published
        // demand. Preserve the retry on a new published base even when the demand is cached.
        retry(key);
        continue;
      }
      const auto failed = failed_.find(key);
      if (failed != failed_.end() && failed->second.count(
          SourceIdentity{candidate.id, candidate.rid, candidate.version})) {
        if (!published.version) retry(key);
        continue;
      }
      source = std::move(candidate); found = true; break;
    }
    if (!found) return;
    const auto cached = cache_.find(key);
    // A persistent cache is still read and filled on the worker, with the same preview.
    const TexturePreview *ready = cached != cache_.end() ? &cached->second
        : persistent_ && persistent_->enabled() ? nullptr : made_preview(key, source);
    if (ready) {
      if (offer(key, *ready)) {
        ++counters->cache_hits; counters->compute_us.push_back(0);
        if (log) log("preview: hash=" + key.hash + " region=" + region_name(key.region) +
            " size=" + std::to_string(key.size) + " compute_ms=0 publication_frames=" +
            std::to_string(frame - source.published_frame));
      } else retry(key);
      return;
    }
    auto &job = batches[key.hash];
    if (!job) job = std::make_shared<Job>();
    job->sources.emplace(key, std::move(source));
  };
  if (demand_changed) {
    for (const auto &[key, candidates] : demand.requests) examine(key, candidates);
  } else for (const auto &key : visit) {
    const auto request = demand.requests.find(key);
    if (request != demand.requests.end()) examine(request->first, request->second);
  }
  const auto unsubmitted = [&](const Job &job) {
    for (const auto &entry : job.sources) retry(entry.first);
  };
  for (const auto &[hash, job] : batches) {
    (void)hash;
    if (!started_) {
      if (!submit_ && !pool_.start(1, 0)) {
        for (const auto &batch : batches) unsubmitted(*batch.second);
        return;
      }
      started_ = true;
    }
    const auto work = [this, job] { compute(job); };
    if (submit_ ? submit_(work) : pool_.submit(work)) {
      jobs_.push_back(job);
      for (const auto &entry : job->sources) pending_.insert(entry.first);
      counters->pending_updates += job->sources.size();
    } else unsubmitted(*job);
  }
}
}  // namespace grc::rs

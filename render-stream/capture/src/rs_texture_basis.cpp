#include "rs_texture_basis.h"

#include <chrono>

#include "rs_basis_encode.h"
#include "rs_sha256.h"
#include "rs_texture_cache.h"
#include "rs_payload_rest.h"

namespace grc {
namespace rs {

static_assert(kDefaultUastcLevel == ::rs::basis::kDefaultUastcLevel,
              "rs_texture_delivery.h and rs_basis_encode.h disagree on the default UASTC level");

namespace {
std::uint64_t now_ns() {
  return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                        std::chrono::steady_clock::now().time_since_epoch())
                                        .count());
}
// Cache the proof by the verified KTX2 hash, independently of the encode's source key.
OpacityPayload basis_opacity(const PageBytes &ktx2, const std::string &hash,
                             std::uint32_t width, std::uint32_t height) {
  TextureCache &cache = texture_cache();
  const CacheKey key{hash, "opacity", "basisu-1.60/astc4x4-linear/gom1/cell2"};
  PageBytes map;
  OpacityPayload out;
  if (cache.get(key, &map, &out.hash) != CacheResult::Hit) {
    map = ::rs::basis::uastc_astc_opacity(ktx2, width, height);
    if (map.empty()) return {};
    out.hash = sha256_hex(map.data(), map.size());
    cache.put(key, out.hash, map.data(), map.size(), "gom1");
  }
  out.payload_bytes = map.size();
  out.body = std::make_shared<const PayloadBytes>(std::move(map));
  code_at_rest(&out.body);
  return out;
}
}  // namespace

TextureWorkerPool &texture_encode_pool() {
  static TextureWorkerPool pool("grc-enc", kMaxEncodeWorkers);
  return pool;
}

void run_basis_job(BasisJob *job, const BasisConfig &config) {
  if (!job->try_start()) return;
  BasisJob::Outcome out;
  // G8kc (D7, D8): a persisted encode of this source at these params is served instead of encoding
  // (verified against its name by the cache); a miss or a corrupt file encodes and stores.
  TextureCache &cache = texture_cache();
  const char *params = ::rs::basis::params_id(config.uastc_level);
  const CacheKey key{job->cache_source(), "uastc", params != nullptr ? params : ""};
  const bool keyed = cache.enabled() && cache_key_valid(key) && !config.fault_corrupt;
  if (keyed) {
    PageBytes bytes;
    std::string hash;
    const CacheResult got = cache.get(key, &bytes, &hash);
    if (got == CacheResult::Hit) {
      out.cache = "hit";
      out.hash = hash;
      out.params = key.params;
      if (config.astc_opacity && !config.fault_perturb) {
        out.opacity = basis_opacity(bytes, hash, job->width(), job->height());
      }
      if (config.fault_perturb && !bytes.empty()) {
        bytes.back() ^= 0x01;  // perturb-ktx2 applies to served bytes too, never to the cache
      }
      out.ktx2 = std::make_shared<const PayloadBytes>(std::move(bytes));
      out.ok = true;
      job->finish(std::move(out));
      return;
    }
    out.cache = got == CacheResult::Corrupt ? "corrupt" : "miss";
  }
  if (config.encode_workers == 0) {
    out.lookup_miss = true;
    job->finish(std::move(out));
    return;
  }
  // TDR: the decoded body is held coded at rest; the encode reads it inflated, on this pool.
  const auto source = rs::identity_of(job->source(), rs::InflateSite::Basis);
  std::vector<PageBytes> levels;
  if (source == nullptr || !grt1_rgba8_levels(*source, job->format(), job->width(), job->height(),
                                              job->mipmaps(), &levels)) {
    out.error = "decoded payload is not an RGBA8/RGB8 GRT1 of the entry's shape";
    job->finish(std::move(out));
    return;
  }
  std::vector<::rs::basis::Level> in;
  std::int64_t w = job->width();
  std::int64_t h = job->height();
  for (const PageBytes &l : levels) {
    in.push_back({static_cast<std::uint32_t>(w), static_cast<std::uint32_t>(h), l.data()});
    w = w > 1 ? w >> 1 : 1;
    h = h > 1 ? h >> 1 : 1;
  }
  texture_delivery_note_encode_run();
  const std::uint64_t t0 = now_ns();
  ::rs::basis::EncodeResult r = ::rs::basis::encode_uastc_ktx2(in.data(), in.size(), config.uastc_level);
  const std::uint64_t t1 = now_ns();
  out.encode_ns = t1 - t0;
  if (!r.ok) {
    out.error = r.error;
    job->finish(std::move(out));
    return;
  }
  if (config.fault_corrupt && r.ktx2.size() > 104) {
    // KTX2 level index: 24-byte entries from byte 80, each led by the level's byte offset (LE u64).
    std::uint64_t at = 0;
    for (int i = 0; i < 8; ++i) at |= static_cast<std::uint64_t>(r.ktx2[80 + i]) << (8 * i);
    if (at < r.ktx2.size()) r.ktx2[at] ^= 0xFF;
  }
  out.hash = sha256_hex(r.ktx2.data(), r.ktx2.size());
  out.hash_ns = now_ns() - t1;
  out.params = r.params_id;
  if (keyed) {
    std::string stored_hash;
    if (!cache.put(key, out.hash, r.ktx2.data(), r.ktx2.size(), "ktx2", &stored_hash)) {
      out.store_failed = true;
    } else if (stored_hash != out.hash) {
      // A peer finished first. Adopt its verified bytes before publishing anything. If the
      // cache has since evicted or lost that file, this job still holds its own complete body.
      PageBytes winner;
      if (cache.get(key, &winner, &stored_hash) == CacheResult::Hit) {
        out.hash = std::move(stored_hash);
        r.ktx2 = std::move(winner);
      } else {
        out.store_failed = true;
      }
    }
  }
  if (config.astc_opacity && !config.fault_perturb && !config.fault_corrupt) {
    out.opacity = basis_opacity(r.ktx2, out.hash, job->width(), job->height());
  }
  if (config.fault_perturb && !r.ktx2.empty()) {
    r.ktx2.back() ^= 0x01;  // perturb-ktx2: after hashing, so the bytes no longer match the hash
  }
  out.ktx2 = std::make_shared<const PayloadBytes>(std::move(r.ktx2));
  out.ok = true;
  job->finish(std::move(out));
}

bool submit_basis_job(const BasisJobPtr &job, const BasisConfig &config, std::size_t limit) {
  return texture_encode_pool().submit([job, config] { run_basis_job(job.get(), config); }, true, limit);
}

}  // namespace rs
}  // namespace grc

#include "rs_texture_basis.h"

#include <algorithm>
#include <chrono>

#include "rs_astc_encode.h"
#include "rs_basis_encode.h"
#include "rs_sha256.h"
#include "rs_texture_cache.h"
#include "rs_payload_recipe.h"
#include "rs_payload_rest.h"
#include "rs_texture_payload.h"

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

// What differs between the codecs of a generated variant. Jobs hold one; it is not shared.
class Generator {
 public:
  virtual ~Generator() = default;
  virtual const char *encoding() const = 0;  // the cache's encoding name
  virtual std::string params() const = 0;
  virtual const char *ext() const = 0;
  virtual std::string opacity_params() const = 0;
  // Whether encode() reads level 0 alone.
  virtual bool base_only() const { return false; }
  // Whether a stored body can be this job's variant.
  virtual bool accepts(const PageBytes &body) const = 0;
  virtual bool encode(const std::vector<PageBytes> &levels, PageBytes *body, std::string *error) = 0;
  // The GOM1 proof of the body's level 0, or empty.
  virtual PageBytes opacity(const PageBytes &body) = 0;

 protected:
  explicit Generator(const BasisJob &job) : job_(job) {}
  // Calls `level(width, height, rgba)` for each level, the first of size `size`.
  template <typename F>
  static void each_level(astc::Size size, const std::vector<PageBytes> &levels, F &&level) {
    auto [w, h] = size;
    for (const PageBytes &l : levels) {
      level(w, h, l.data());
      w = std::max<std::uint32_t>(1, w >> 1);
      h = std::max<std::uint32_t>(1, h >> 1);
    }
  }
  const BasisJob &job_;
};

class UastcGenerator final : public Generator {
 public:
  UastcGenerator(const BasisJob &job, int level) : Generator(job), level_(level) {}
  const char *encoding() const override { return "uastc"; }
  std::string params() const override {
    const char *id = ::rs::basis::params_id(level_);
    return id != nullptr ? id : "";
  }
  const char *ext() const override { return "ktx2"; }
  std::string opacity_params() const override { return "basisu-1.60/astc4x4-linear/gom1/cell2"; }
  bool accepts(const PageBytes &) const override { return true; }
  bool encode(const std::vector<PageBytes> &levels, PageBytes *body, std::string *error) override {
    std::vector<::rs::basis::Level> in;
    const astc::Size size{static_cast<std::uint32_t>(job_.width()), static_cast<std::uint32_t>(job_.height())};
    each_level(size, levels, [&in](std::uint32_t w, std::uint32_t h, const std::uint8_t *rgba) {
      in.push_back({w, h, rgba});
    });
    ::rs::basis::EncodeResult r = ::rs::basis::encode_uastc_ktx2(in.data(), in.size(), level_);
    if (!r.ok) *error = r.error;
    *body = std::move(r.ktx2);
    return r.ok;
  }
  PageBytes opacity(const PageBytes &body) override {
    return ::rs::basis::uastc_astc_opacity(body, job_.width(), job_.height());
  }

 private:
  int level_;
};

// An ASTC_4x4 GRT1 payload of the entry's shape, or for a Reduced job of the reduced one.
class AstcGenerator final : public Generator {
 public:
  explicit AstcGenerator(const BasisJob &job)
      : Generator(job), reduced_(job.kind() == GeneratedKind::Reduced),
        entry_{static_cast<std::uint32_t>(job.width()), static_cast<std::uint32_t>(job.height())},
        size_(reduced_ ? astc::reduced_size(entry_.width, entry_.height) : entry_) {
    const std::int64_t bytes = block_data_bytes(kFormat, size_.width, size_.height, job.mipmaps());
    data_bytes_ = static_cast<std::size_t>(std::max<std::int64_t>(bytes, 0));
    payload_header(payload_meta(kFormat, size_.width, size_.height, job.mipmaps(), bytes), data_bytes_,
                   &header_);
  }
  const char *encoding() const override { return "astc"; }
  std::string params() const override { return reduced_ ? astc::kReducedParamsId : astc::kParamsId; }
  const char *ext() const override { return "grt.zst"; }
  std::string opacity_params() const override {
    if (!reduced_) return astc::kOpacityParamsId;
    return std::string(astc::kReducedOpacityParamsId) + "/" + std::to_string(entry_.width) + "x" +
           std::to_string(entry_.height);
  }
  bool base_only() const override { return reduced_; }
  bool accepts(const PageBytes &body) const override {
    return body.size() == header_.size() + data_bytes_ &&
           std::equal(header_.begin(), header_.end(), body.begin());
  }
  bool encode(const std::vector<PageBytes> &levels, PageBytes *body, std::string *error) override {
    std::vector<PageBytes> small;
    if (reduced_ && (std::max(entry_.width, entry_.height) <= astc::kReducedSide ||
                     !astc::reduced_levels(levels[0].data(), entry_, job_.mipmaps(), &small))) {
      *error = "the image cannot be reduced to 4096";
      return false;
    }
    std::vector<astc::Level> in;
    each_level(size_, reduced_ ? small : levels, [&in](std::uint32_t w, std::uint32_t h, const std::uint8_t *rgba) {
      in.push_back({w, h, rgba});
    });
    *body = header_;
    if (!codec_.encode(in.data(), in.size(), body, error)) return false;
    if (accepts(*body)) return true;
    *error = "the encoded levels are not an ASTC_4x4 payload of the entry's shape";
    return false;
  }
  PageBytes opacity(const PageBytes &body) override {
    if (!accepts(body)) return {};
    const std::uint8_t *blocks = body.data() + header_.size();
    const std::size_t bytes = astc::level_bytes(size_.width, size_.height);
    return reduced_ ? codec_.reduced_opacity(blocks, bytes, size_, entry_)
                    : codec_.opacity(blocks, bytes, size_.width, size_.height);
  }

 private:
  static constexpr const char *kFormat = "ASTC_4x4";
  bool reduced_;
  astc::Size entry_;
  astc::Size size_;  // the body's
  PageBytes header_;
  std::size_t data_bytes_ = 0;
  astc::Codec codec_;
};

std::unique_ptr<Generator> make_generator(const BasisJob &job, const BasisConfig &config) {
  if (config.codec == GeneratedCodec::Astc) return std::make_unique<AstcGenerator>(job);
  return std::make_unique<UastcGenerator>(job, config.uastc_level);
}

// The proof is cached by the body's verified hash, independently of the encode's source key, and
// under the codec's own params: a proof never carries over from one codec's body to another's.
OpacityPayload body_opacity(Generator &generator, const PageBytes &body, const std::string &hash) {
  TextureCache &cache = texture_cache();
  const CacheKey key{hash, "opacity", generator.opacity_params()};
  PageBytes map;
  OpacityPayload out;
  if (cache.get(key, &map, &out.hash) != CacheResult::Hit) {
    map = generator.opacity(body);
    if (map.empty()) return {};
    out.hash = sha256_hex(map.data(), map.size());
    cache.put(key, out.hash, map.data(), map.size(), "gom1");
  }
  out.payload_bytes = map.size();
  out.body = std::make_shared<const PayloadBytes>(std::move(map));
  code_at_rest(&out.body);
  return out;
}

// The served body. A GRT1 body is coded at rest; code_at_rest() leaves a KTX2 file as it is.
PayloadPtr served_body(PageBytes body, const BasisConfig &config) {
  if (config.fault_perturb && !body.empty()) {
    body.back() ^= 0x01;  // after hashing, so the bytes no longer match the hash; never cached
  }
  PayloadPtr out = std::make_shared<const PayloadBytes>(std::move(body));
  if (config.codec == GeneratedCodec::Astc) code_at_rest(&out);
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
  out.queue_ns = now_ns() - job->created_ns();
  const auto generator = make_generator(*job, config);
  // G8kc (D7, D8): a persisted encode of this source at these params is served instead of encoding
  // (verified against its name by the cache); a miss or a corrupt file encodes and stores.
  TextureCache &cache = texture_cache();
  const CacheKey key{job->cache_source(), generator->encoding(), generator->params()};
  const bool keyed = cache.enabled() && cache_key_valid(key) && !config.fault_corrupt;
  if (keyed) {
    PageBytes bytes;
    std::string hash;
    const CacheResult got = cache.get(key, &bytes, &hash);
    if (got == CacheResult::Hit && generator->accepts(bytes)) {
      out.cache = "hit";
      out.hash = hash;
      out.params = key.params;
      if (config.astc_opacity && !config.fault_perturb) {
        out.opacity = body_opacity(*generator, bytes, hash);
      }
      out.body = served_body(std::move(bytes), config);
      out.ok = true;
      job->finish(std::move(out));
      return;
    }
    if (got == CacheResult::Hit) cache.reject(key, hash);  // a body of another shape
    out.cache = got == CacheResult::Miss ? "miss" : "corrupt";
  }
  if (config.encode_workers == 0) {
    out.lookup_miss = true;
    job->finish(std::move(out));
    return;
  }
  // TDR: the decoded body is held coded at rest; the encode reads it inflated, on this pool.
  const auto source = rs::identity_of(rs::materialized(job->source()), rs::InflateSite::Basis);
  std::vector<PageBytes> levels;
  if (source == nullptr || !grt1_rgba8_levels(*source, job->format(), job->width(), job->height(),
                                              job->mipmaps(), &levels, generator->base_only())) {
    out.error = "decoded payload is not an RGBA8/RGB8 GRT1 of the entry's shape";
    job->finish(std::move(out));
    return;
  }
  texture_delivery_note_encode_run(job->kind());
  PageBytes body;
  const std::uint64_t t0 = now_ns();
  const bool encoded = generator->encode(levels, &body, &out.error);
  const std::uint64_t t1 = now_ns();
  out.encode_ns = t1 - t0;
  if (!encoded) {
    job->finish(std::move(out));
    return;
  }
  if (config.fault_corrupt && body.size() > 104) {
    // KTX2 level index: 24-byte entries from byte 80, each led by the level's byte offset (LE u64).
    std::uint64_t at = 0;
    for (int i = 0; i < 8; ++i) at |= static_cast<std::uint64_t>(body[80 + i]) << (8 * i);
    if (at < body.size()) body[at] ^= 0xFF;
  }
  out.hash = sha256_hex(body.data(), body.size());
  out.hash_ns = now_ns() - t1;
  out.params = key.params;
  if (keyed) {
    std::string stored_hash;
    if (!cache.put(key, out.hash, body.data(), body.size(), generator->ext(), &stored_hash)) {
      out.store_failed = true;
    } else if (stored_hash != out.hash) {
      // A peer finished first. Adopt its verified bytes before publishing anything. If the
      // cache has since evicted or lost that file, this job still holds its own complete body.
      PageBytes winner;
      if (cache.get(key, &winner, &stored_hash) == CacheResult::Hit && generator->accepts(winner)) {
        out.hash = std::move(stored_hash);
        body = std::move(winner);
      } else {
        out.store_failed = true;
      }
    }
  }
  // Only now are the bytes final, so the proof describes what is published.
  if (config.astc_opacity && !config.fault_perturb && !config.fault_corrupt) {
    out.opacity = body_opacity(*generator, body, out.hash);
  }
  out.body = served_body(std::move(body), config);
  out.ok = true;
  job->finish(std::move(out));
}

bool submit_basis_job(const BasisJobPtr &job, const BasisConfig &config, std::size_t limit) {
  return texture_encode_pool().submit([job, config] { run_basis_job(job.get(), config); }, true, limit);
}

}  // namespace rs
}  // namespace grc

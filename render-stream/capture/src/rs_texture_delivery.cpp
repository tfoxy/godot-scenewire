#include "rs_texture_delivery.h"
#include "rs_astc_encode.h"
#include "rs_astc_reduce.h"
#include "rs_dev_paths.h"
#include "rs_resource_log.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <mutex>

namespace grc {
namespace rs {

namespace {
std::mutex g_policy_mutex;
DeliveryPolicy g_policy;
std::atomic<bool> g_block_enabled{false};
std::atomic<bool> g_opacity_enabled{false};
std::atomic<std::uint64_t> g_payload_limit{0};
std::mutex g_stats_mutex;
DeliveryStats g_stats;
std::atomic<bool> g_basis_enabled{false};
BasisConfig g_basis_config;  // under g_policy_mutex
BasisStats g_basis_stats;    // under g_stats_mutex

// A decimal integer in [lo, hi]; false on anything else.
bool parse_int(const char *text, std::int64_t lo, std::int64_t hi, std::int64_t *out) {
  if (text == nullptr || *text == '\0') {
    return false;
  }
  std::int64_t v = 0;
  for (const char *c = text; *c != '\0'; ++c) {
    if (*c < '0' || *c > '9' || v > hi) {
      return false;
    }
    v = v * 10 + (*c - '0');
  }
  if (v < lo || v > hi) {
    return false;
  }
  *out = v;
  return true;
}

// render-stream.md "Texture payload": block edge, right shift, family.
struct BlockFormat {
  const char *name;
  int block;
  int shift;
  const char *family;
};
constexpr BlockFormat kBlockFormats[] = {
    {"DXT1", 4, 1, "s3tc"},       {"DXT3", 4, 0, "s3tc"},        {"DXT5", 4, 0, "s3tc"},
    {"RGTC_R", 4, 1, "rgtc"},     {"RGTC_RG", 4, 0, "rgtc"},     {"BPTC_RGBA", 4, 0, "bptc"},
    {"ETC", 4, 1, "etc2"},        {"ETC2_R11", 4, 1, "etc2"},    {"ETC2_R11S", 4, 1, "etc2"},
    {"ETC2_RG11", 4, 0, "etc2"},  {"ETC2_RG11S", 4, 0, "etc2"},  {"ETC2_RGB8", 4, 1, "etc2"},
    {"ETC2_RGBA8", 4, 0, "etc2"}, {"ETC2_RGB8A1", 4, 1, "etc2"}, {"ASTC_4x4", 4, 0, "astc"},
    {"ASTC_8x8", 8, 2, "astc"},
};

const BlockFormat *find_block(const std::string &format) {
  for (const BlockFormat &f : kBlockFormats) {
    if (format == f.name) {
      return &f;
    }
  }
  return nullptr;
}
}  // namespace

bool parse_delivery_policy(const char *mode, DeliveryPolicy *out, std::string *error) {
  *out = DeliveryPolicy();
  if (mode == nullptr || *mode == '\0') {
    return true;
  }
  const std::string text(mode);
  if (text != "rgba" && text != "passthrough" && text != "basis-uastc" && text != "basis-etc1s" &&
      text != "astc") {
    *error = "invalid GRC_TEXTURE_DELIVERY=" + text +
             " (expected rgba, passthrough, basis-uastc, basis-etc1s or astc)";
    return false;
  }
  out->mode = text;
  out->set = true;
  return true;
}

void texture_delivery_set_policy(const DeliveryPolicy &policy) {
  std::lock_guard<std::mutex> lock(g_policy_mutex);
  g_policy = policy;
}

DeliveryPolicy texture_delivery_policy() {
  std::lock_guard<std::mutex> lock(g_policy_mutex);
  return g_policy;
}

bool delivery_mode_implemented(const DeliveryPolicy &policy, std::string *error) {
  if (policy.mode == "rgba" || policy.mode == "passthrough" || mode_generates_variant(policy.mode)) {
    return true;
  }
  *error = "texture-delivery-unimplemented: GRC_TEXTURE_DELIVERY=" + policy.mode +
           " is not implemented yet (texture-delivery-design.md: G8ke); use rgba, passthrough, "
           "basis-uastc or astc";
  return false;
}

bool mode_offers_block(const std::string &mode) {
  return mode == "passthrough" || mode_generates_variant(mode);
}

bool mode_generates_variant(const std::string &mode) {
  return mode == "basis-uastc" || mode == "astc";
}

const char *generated_codec_name(GeneratedCodec codec) {
  return codec == GeneratedCodec::Astc ? "astc" : "uastc";
}

bool select_generated_codec(const std::string &mode, BasisConfig *config, std::string *error) {
  config->codec = mode == "astc" ? GeneratedCodec::Astc : GeneratedCodec::Uastc;
  if (config->codec == GeneratedCodec::Astc && config->fault_corrupt) {
    // Only a test build can set the fault, and a release build must not contain its variable's name.
    *error = "the corrupt-ktx2 encode fault needs a mode that makes KTX2 (GRC_TEXTURE_DELIVERY=astc does not)";
    return false;
  }
  return true;
}

void texture_delivery_set_block(bool enabled) {
  g_block_enabled.store(enabled, std::memory_order_release);
  std::lock_guard<std::mutex> lock(g_stats_mutex);
  g_stats = DeliveryStats();
}

bool texture_delivery_block_enabled() { return g_block_enabled.load(std::memory_order_acquire); }

const char *block_format_family(const std::string &format) {
  const BlockFormat *f = find_block(format);
  return f != nullptr ? f->family : nullptr;
}

namespace {
const char *offered_block_family(const std::string &decoded, const std::string &block,
                                 const std::string &format, std::uint64_t bytes) {
  return !block.empty() && block != decoded && bytes > 0 ? block_format_family(format) : nullptr;
}
}  // namespace

GeneratedHold BasisDemand::describe(const PayloadCopy &copy) {
  const char *family = copy.block_bytes && copy.block_payload_bytes > 0 ?
      offered_block_family(copy.hash, copy.block_hash, copy.block_format,
                           static_cast<std::uint64_t>(copy.block_payload_bytes)) : nullptr;
  const auto size_case = copy.width % 4 != 0 || copy.height % 4 != 0 ? kBlockCases : 0;
  const auto family_case = family == nullptr ? 0 : block_case(family);
  GeneratedHold out;
  out.block_case = static_cast<std::uint8_t>(size_case + family_case);
  out.side = static_cast<std::uint32_t>(
      std::clamp<std::int64_t>(std::max(copy.width, copy.height), 0, kNoLimit));
  return out;
}

std::int64_t block_data_bytes(const std::string &format, std::int64_t width, std::int64_t height,
                              bool mipmaps) {
  const BlockFormat *f = find_block(format);
  if (f == nullptr || width <= 0 || height <= 0) {
    return -1;
  }
  std::int64_t total = 0;
  std::int64_t w = width;
  std::int64_t h = height;
  while (true) {
    const std::int64_t bw = (w + f->block - 1) / f->block * f->block;
    const std::int64_t bh = (h + f->block - 1) / f->block * f->block;
    total += (bw * bh) >> f->shift;
    if (!mipmaps || (w == 1 && h == 1)) {
      break;
    }
    w = w > 1 ? w >> 1 : 1;
    h = h > 1 ? h >> 1 : 1;
  }
  return total;
}

void texture_delivery_note_block(bool built, std::uint64_t payload_bytes) {
  std::lock_guard<std::mutex> lock(g_stats_mutex);
  if (built) {
    ++g_stats.block_built;
    g_stats.block_bytes += static_cast<std::int64_t>(payload_bytes);
  } else {
    ++g_stats.block_declined;
  }
}

DeliveryStats texture_delivery_stats() {
  std::lock_guard<std::mutex> lock(g_stats_mutex);
  return g_stats;
}

rs2::TextureDeliveryDeclaration declare_texture_delivery(const DeliveryPolicy &policy) {
  rs2::TextureDeliveryDeclaration declaration;
  declaration.mode = policy.mode;
  declaration.has_encoder = mode_generates_variant(policy.mode);  // etc1s is G8ke's
  if (declaration.has_encoder) {
    declaration.encoder = policy.mode == "astc" ? astc::kEncoderName : kBasisEncoderName;
  }
  return declaration;
}

bool parse_opacity_maps(const char *value, bool *on, std::string *error) {
  const std::string text = value != nullptr ? value : "";
  *on = text == "on";
  if (text.empty() || text == "off" || *on) return true;
  *error = "invalid GRC_OPACITY_MAPS=" + text + " (expected off or on)";
  return false;
}
void texture_opacity_set_enabled(bool on) { g_opacity_enabled.store(on); }
bool texture_opacity_enabled() { return g_opacity_enabled.load(); }

std::vector<rs2::TextureVariant> texture_variants(const VariantRequest &request) {
  std::vector<rs2::TextureVariant> out;
  // `block`: the hooked bytes.
  if (offered_block_family(request.hash, request.block.hash, request.block.format,
                           request.block.payload_bytes) != nullptr &&
      mode_offers_block(texture_delivery_policy().mode)) {
    rs2::TextureVariant block;
    block.encoding = rs2::VariantEncoding::Block;
    block.hash = request.block.hash;
    block.payload_bytes = request.block.payload_bytes;
    block.has_format = true;
    block.format = request.block.format;
    block.opacity_hash = request.block.opacity_hash;
    block.opacity_payload_bytes = request.block.opacity_payload_bytes;
    out.push_back(std::move(block));
  }
  // The generated variants, once their lazy encodes finished, in the mode's encodings.
  const std::string mode = texture_delivery_policy().mode;
  for (const GeneratedKind kind : kGeneratedKinds) {
    const GeneratedVariant &made = request.generated[kind];
    if (made.hash.empty() || made.hash == request.hash || made.hash == request.block.hash ||
        made.payload_bytes == 0 || made.params.empty() || !mode_generates_variant(mode)) {
      continue;
    }
    rs2::TextureVariant variant;
    variant.encoding = mode != "astc" ? rs2::VariantEncoding::Uastc
                       : kind == GeneratedKind::Reduced ? rs2::VariantEncoding::Astc4096
                                                        : rs2::VariantEncoding::Astc;
    variant.hash = made.hash;
    variant.payload_bytes = made.payload_bytes;
    variant.has_format = mode == "astc";
    if (variant.has_format) variant.format = "ASTC_4x4";
    variant.has_params = true;
    variant.params = made.params;
    variant.opacity_hash = made.opacity_hash;
    variant.opacity_payload_bytes = made.opacity_payload_bytes;
    out.push_back(std::move(variant));
  }
  if (const std::uint64_t limit = g_payload_limit.load(); limit != 0) {
    std::erase_if(out, [limit](const rs2::TextureVariant &v) { return v.payload_bytes > limit; });
    for (rs2::TextureVariant &v : out) {
      if (v.opacity_payload_bytes <= limit) continue;
      v.opacity_hash.clear();
      v.opacity_payload_bytes = 0;
    }
  }
  return out;
}

void texture_delivery_set_payload_limit(std::uint64_t max_bytes) {
  g_payload_limit.store(max_bytes);
}

bool parse_basis_config(const char *level, const char *min_px, const char *workers,
                        const char *wait_frame, const char *fault, BasisConfig *out,
                        std::string *error, const char *drain) {
  *out = BasisConfig();
  out->uastc_level = kDefaultUastcLevel;
  std::int64_t v = 0;
  if (level != nullptr && *level != '\0') {
    if (!parse_int(level, 0, 4, &v)) {
      *error = std::string("invalid GRC_TEXTURE_UASTC_LEVEL=") + level + " (expected 0..4)";
      return false;
    }
    out->uastc_level = static_cast<int>(v);
  }
  if (min_px != nullptr && *min_px != '\0') {
    if (!parse_int(min_px, 1, 1LL << 40, &v)) {
      *error = std::string("invalid GRC_TEXTURE_BASIS_MIN_PX=") + min_px +
               " (expected a texel count >= 1)";
      return false;
    }
    out->min_px = v;
  }
  if (workers != nullptr && *workers != '\0') {
    if (!parse_int(workers, 0, kMaxEncodeWorkers, &v)) {
      *error = std::string("invalid GRC_TEXTURE_ENCODE_WORKERS=") + workers +
               " (expected 0.." + std::to_string(kMaxEncodeWorkers) + ")";
      return false;
    }
    out->encode_workers = static_cast<int>(v);
  }
  if (wait_frame != nullptr && *wait_frame != '\0') {
    if (!parse_int(wait_frame, 0, 1LL << 40, &v)) {
      *error = std::string("invalid GRC_TEXTURE_ENCODE_WAIT_FRAME=") + wait_frame +
               " (expected a frame number)";
      return false;
    }
    out->wait_frame = static_cast<std::uint64_t>(v);
  }
#if SCENEWIRE_DEV_PATHS
  if (fault != nullptr && *fault != '\0') {
    if (std::string(fault) != "perturb-ktx2" && std::string(fault) != "corrupt-ktx2") {
      *error = std::string("invalid GRC_TEXTURE_ENCODE_FAULT=") + fault +
               " (expected perturb-ktx2 or corrupt-ktx2)";
      return false;
    }
    out->fault_perturb = std::string(fault) == "perturb-ktx2";
    out->fault_corrupt = std::string(fault) == "corrupt-ktx2";
  }
#else
  (void)fault;  // release builds read no fault switch (GRC_TEST_SWITCH): always unset
#endif
  if (drain != nullptr && *drain != '\0') {
    if (std::string(drain) != "0" && std::string(drain) != "1") {
      *error = std::string("invalid GRC_TEXTURE_ENCODE_DRAIN=") + drain + " (expected 0 or 1)";
      return false;
    }
    out->drain = std::string(drain) == "1";
  }
  return true;
}

void texture_delivery_set_basis(bool enabled, const BasisConfig &config) {
  {
    std::lock_guard<std::mutex> lock(g_policy_mutex);
    g_basis_config = config;
  }
  g_basis_enabled.store(enabled, std::memory_order_release);
  std::lock_guard<std::mutex> lock(g_stats_mutex);
  g_basis_stats = BasisStats();
}

bool texture_delivery_basis_enabled() { return g_basis_enabled.load(std::memory_order_acquire); }

BasisConfig texture_delivery_basis_config() {
  std::lock_guard<std::mutex> lock(g_policy_mutex);
  return g_basis_config;
}

const char *basis_result_name(BasisResult result) {
  switch (result) {
    case BasisResult::Pending: return "pending";
    case BasisResult::Updated: return "declined-updated";
    case BasisResult::Format: return "declined-format";
    case BasisResult::Small: return "declined-small";
    case BasisResult::Encoded: return "encoded";
    case BasisResult::CacheHit: return "cache-hit";
    case BasisResult::CacheMiss: return "cache-miss";
    case BasisResult::Failed: return "failed";
    case BasisResult::Unavailable: return "unavailable";
    case BasisResult::Cancelled: return "cancelled";
    case BasisResult::StoreFailed: return "store-failed";
  }
  return "failed";
}

bool generates_kind(GeneratedCodec codec, GeneratedKind kind, std::int64_t width, std::int64_t height) {
  return kind == GeneratedKind::Full ||
         (codec == GeneratedCodec::Astc && std::max(width, height) > astc::kReducedSide);
}

BasisResult basis_decline(const std::string &format, std::int64_t width,
                          std::int64_t height, bool updated, std::int64_t min_px) {
  if (format != "RGBA8" && format != "RGB8") {
    return BasisResult::Format;
  }
  if (updated) {
    return BasisResult::Updated;
  }
  if (width <= 0 || height <= 0 || width * height < min_px) {
    return BasisResult::Small;
  }
  return BasisResult::Pending;
}

bool grt1_rgba8_levels(const PageBytes &grt1, const std::string &format,
                       std::int64_t width, std::int64_t height, bool mipmaps,
                       std::vector<PageBytes> *levels, bool base_only) {
  levels->clear();
  const int bpp = format == "RGBA8" ? 4 : (format == "RGB8" ? 3 : 0);
  if (bpp == 0 || width <= 0 || height <= 0 || grt1.size() < 16) {
    return false;
  }
  static const std::uint8_t kMagic[8] = {0x47, 0x52, 0x54, 0x31, 0x0D, 0x0A, 0x1A, 0x0A};
  if (!std::equal(kMagic, kMagic + 8, grt1.begin())) {
    return false;
  }
  auto u32 = [&grt1](std::size_t at) {
    return static_cast<std::uint32_t>(grt1[at]) | (static_cast<std::uint32_t>(grt1[at + 1]) << 8) |
           (static_cast<std::uint32_t>(grt1[at + 2]) << 16) |
           (static_cast<std::uint32_t>(grt1[at + 3]) << 24);
  };
  const std::size_t meta_len = u32(8);
  if (12 + meta_len + 4 > grt1.size()) {
    return false;
  }
  const std::size_t data_len = u32(12 + meta_len);
  std::size_t at = 12 + meta_len + 4;
  if (at + data_len != grt1.size()) {
    return false;
  }
  std::int64_t w = width;
  std::int64_t h = height;
  while (true) {
    const std::size_t n = static_cast<std::size_t>(w * h);
    if (at + n * static_cast<std::size_t>(bpp) > grt1.size()) {
      levels->clear();
      return false;
    }
    if (!base_only || levels->empty()) {
      PageBytes rgba(n * 4);
      const std::uint8_t *src = grt1.data() + at;
      for (std::size_t px = 0; px < n; ++px) {
        rgba[px * 4 + 0] = src[px * bpp + 0];
        rgba[px * 4 + 1] = src[px * bpp + 1];
        rgba[px * 4 + 2] = src[px * bpp + 2];
        rgba[px * 4 + 3] = bpp == 4 ? src[px * bpp + 3] : 255;
      }
      levels->push_back(std::move(rgba));
    }
    at += n * static_cast<std::size_t>(bpp);
    if (!mipmaps || (w == 1 && h == 1)) {
      break;
    }
    w = std::max<std::int64_t>(1, w >> 1);
    h = std::max<std::int64_t>(1, h >> 1);
  }
  if (at != grt1.size()) {
    levels->clear();
    return false;
  }
  return true;
}

void texture_delivery_note_basis_decline(BasisResult reason) {
  std::lock_guard<std::mutex> lock(g_stats_mutex);
  switch (reason) {
    case BasisResult::Updated: ++g_basis_stats.declined_updated; break;
    case BasisResult::Format: ++g_basis_stats.declined_format; break;
    case BasisResult::Small: ++g_basis_stats.declined_small; break;
    default: break;
  }
}

void texture_delivery_note_encode_run(GeneratedKind kind) {
  std::lock_guard<std::mutex> lock(g_stats_mutex);
  if (kind == GeneratedKind::Reduced) ++g_basis_stats.reduced.encodes_run;
  ++g_basis_stats.encodes_run;
}

void texture_delivery_note_basis_submit() {
  std::lock_guard<std::mutex> lock(g_stats_mutex);
  ++g_basis_stats.encodes_submitted;
}

void texture_delivery_note_basis_result(bool attached, bool stale, const BasisJob &job) {
  std::lock_guard<std::mutex> lock(g_stats_mutex);
  const BasisJob::Outcome &o = job.outcome();
  const bool reduced = job.kind() == GeneratedKind::Reduced;
  if (o.error == "abandoned") {
    return;
  }
  g_basis_stats.queue_ns_total += o.queue_ns;
  g_basis_stats.queue_ns_max = std::max(g_basis_stats.queue_ns_max, o.queue_ns);
  if (o.cache == "miss" || o.cache == "corrupt") ++g_basis_stats.cache_misses;
  if (o.cache == "hit") {
    ++g_basis_stats.cache_hits;
    if (reduced) ++g_basis_stats.reduced.cache_hits;
  } else if (o.encode_ns != 0) {
    g_basis_stats.encode_ns_total += o.encode_ns;
    g_basis_stats.encode_ns_max = std::max(g_basis_stats.encode_ns_max, o.encode_ns);
    astc::Size size{static_cast<std::uint32_t>(job.width()), static_cast<std::uint32_t>(job.height())};
    if (reduced) size = astc::reduced_size(size.width, size.height);
    g_basis_stats.encode_px_total += std::uint64_t{size.width} * size.height;
  }
  if (stale) {
    ++g_basis_stats.stale;
  } else if (attached) {
    ++g_basis_stats.built;
    if (reduced) ++g_basis_stats.reduced.built;
    g_basis_stats.bytes += o.body != nullptr ? static_cast<std::int64_t>(o.body->identity_size()) : 0;
  } else if (!o.lookup_miss) {
    ++g_basis_stats.failed;
    if (reduced) ++g_basis_stats.reduced.failed;
  }
}

BasisStats texture_delivery_basis_stats() {
  std::lock_guard<std::mutex> lock(g_stats_mutex);
  return g_basis_stats;
}

}  // namespace rs
}  // namespace grc

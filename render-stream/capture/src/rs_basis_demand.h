#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string_view>

#include "rs_astc_reduce.h"

namespace grc::rs {

struct PayloadCopy;

// The variants the host makes for one texture. `Full` has the texture's size (uastc or astc, as the
// delivery mode says). `Reduced` is `astc4096`, for a texture with a side over 4096 and viewers that
// cannot upload that size. Each has its own job, outcome and pending name.
enum class GeneratedKind : std::uint8_t { Full, Reduced };
inline constexpr GeneratedKind kGeneratedKinds[] = {GeneratedKind::Full, GeneratedKind::Reduced};

// One value for each generated variant.
template <typename T>
struct PerKind {
  std::array<T, std::size(kGeneratedKinds)> values{};
  T &operator[](GeneratedKind kind) { return values[static_cast<std::size_t>(kind)]; }
  const T &operator[](GeneratedKind kind) const { return values[static_cast<std::size_t>(kind)]; }
  auto begin() { return values.begin(); }
  auto end() { return values.end(); }
  auto begin() const { return values.begin(); }
  auto end() const { return values.end(); }
  bool operator==(const PerKind &) const = default;
};

// What an image is to the demand: its block case, its longest side, and the generated variants that
// may still come for it (none: nothing to wait for).
struct GeneratedHold {
  std::uint8_t block_case = 0;
  std::uint32_t side = 0;
  PerKind<bool> open;
  explicit operator bool() const { return open[GeneratedKind::Full] || open[GeneratedKind::Reduced]; }
  bool operator==(const GeneratedHold &) const = default;
};

// Which images need which generated variant, for one hello or for the union of several. A case is one
// offered block family (including no block), for aligned or unaligned level zero.
struct BasisDemand {
 private:
  friend struct DecodedDemand;  // the same cases, read from the same hello
  static constexpr std::string_view kBlockFamilies[] = {"", "s3tc", "bptc", "rgtc", "etc2", "astc"};
  static constexpr std::size_t kBlockCases = sizeof(kBlockFamilies) / sizeof(kBlockFamilies[0]);

 public:
  static constexpr std::size_t kCases = 2 * kBlockCases;
  static constexpr std::uint32_t kNoLimit = std::numeric_limits<std::uint32_t>::max();
  // For each case, the longest side up to which the full variant is wanted. 0: not at all.
  std::array<std::uint32_t, kCases> full{};
  // The side over which the reduced variant is wanted. A viewer's limit, so no smaller than 4096.
  std::uint32_t reduced_over = kNoLimit;

  // `generated`: the encoding the host makes (`uastc` or `astc`). Only an ASTC demand reads the hello's
  // `astcmax<N>`.
  static BasisDemand from_hello(std::string_view encodings, std::string_view gpu_formats,
                                std::string_view receiver_kind, std::string_view generated = "uastc");
  // A demand that covers every other one.
  static constexpr BasisDemand all() {
    BasisDemand demand;
    demand.full.fill(kNoLimit);
    demand.reduced_over = 0;
    return demand;
  }
  // The image's case and longest side, with no variant open.
  static GeneratedHold describe(const PayloadCopy &copy);

  bool any() const { return *this != BasisDemand{}; }
  bool wants(const GeneratedHold &image, GeneratedKind kind) const {
    if (kind == GeneratedKind::Reduced) return image.side > reduced_over;
    return full[image.block_case] != 0 && image.side <= full[image.block_case];
  }
  bool wants(const PayloadCopy &copy, GeneratedKind kind = GeneratedKind::Full) const {
    return any() && wants(describe(copy), kind);
  }
  // Whether it wants a variant of the image that may still come.
  bool waits_for(const GeneratedHold &image) const {
    return std::any_of(std::begin(kGeneratedKinds), std::end(kGeneratedKinds),
                       [&](GeneratedKind kind) { return image.open[kind] && wants(image, kind); });
  }
  void unite(const BasisDemand &other) {
    for (std::size_t i = 0; i < kCases; ++i) full[i] = std::max(full[i], other.full[i]);
    reduced_over = std::min(reduced_over, other.reduced_over);
  }
  // Whether it wants everything `other` does.
  bool covers(const BasisDemand &other) const {
    BasisDemand both = *this;
    both.unite(other);
    return both == *this;
  }
  bool operator==(const BasisDemand &) const = default;

 private:
  static std::size_t block_case(std::string_view family) {
    for (std::size_t i = 1; i < kBlockCases; ++i) {
      if (kBlockFamilies[i] == family) return i;
    }
    return 0;
  }

  static bool bc_family(std::size_t family) {
    return family >= 1 && family <= 3;
  }

  static std::string_view next_offer(std::string_view &list) {
    const auto comma = list.find(',');
    const auto token = list.substr(0, comma);
    list = comma == std::string_view::npos ? std::string_view{} : list.substr(comma + 1);
    return token;
  }

  // The first well-formed `astcmax<N>` of the list, 1 to 9 digits without a leading zero.
  static std::uint32_t astc_limit(std::string_view encodings) {
    constexpr std::string_view name = "astcmax";
    while (!encodings.empty()) {
      auto token = next_offer(encodings);
      if (!token.starts_with(name)) continue;
      token.remove_prefix(name.size());
      if (token.empty() || token.size() > 9 || token[0] == '0' ||
          !std::all_of(token.begin(), token.end(), [](char c) { return c >= '0' && c <= '9'; })) {
        continue;
      }
      std::uint32_t limit = 0;
      for (const char c : token) limit = limit * 10 + static_cast<std::uint32_t>(c - '0');
      return limit;
    }
    return kNoLimit;
  }
};

// Up to which size every connected receiver takes a texture's `block` variant, so that none needs its
// decoded payload. The cases are BasisDemand's: a block family (including no block) with an aligned or
// unaligned level zero. Anything a hello does not settle counts as needing the decoded payload.
struct DecodedDemand {
  static constexpr std::size_t kCases = BasisDemand::kCases;
  static constexpr std::uint32_t kNoLimit = BasisDemand::kNoLimit;
  // The longest side a web receiver that states no limit is taken to upload. Every WebGL2 device in
  // use takes one this large; a device that does not still gets the payload, because its request waits
  // for it to be made.
  static constexpr std::uint32_t kSafeSide = 4096;

  // A texture as the demand sees it: its case and its longest side.
  struct Image {
    std::uint8_t block_case = 0;
    std::uint32_t side = 0;
  };

  std::array<std::uint32_t, kCases> block_up_to = unlimited();
  bool viewers = false;  // a receiver is connected; without one nothing is known

  static Image describe(std::string_view family, std::int64_t width, std::int64_t height) {
    const bool unaligned = width % 4 != 0 || height % 4 != 0;
    return {static_cast<std::uint8_t>(BasisDemand::block_case(family) + (unaligned ? kCases / 2 : 0)),
            static_cast<std::uint32_t>(std::clamp<std::int64_t>(std::max(width, height), 0, kNoLimit))};
  }
  static DecodedDemand from_hello(std::string_view encodings, std::string_view gpu_formats,
                                  std::string_view receiver_kind) {
    std::uint32_t gpu = 0;
    while (!gpu_formats.empty()) gpu |= 1u << BasisDemand::block_case(BasisDemand::next_offer(gpu_formats));
    const bool native = receiver_kind == "native";
    // The receiver takes no block over the limit it states.
    std::uint32_t limit = BasisDemand::astc_limit(encodings);
    if (limit == kNoLimit && !native) limit = kSafeSide;
    const bool block_first = BasisDemand::next_offer(encodings) == "block";
    DecodedDemand out;
    out.viewers = true;
    for (std::size_t slot = 0; slot < kCases; ++slot) {
      const auto family = slot % (kCases / 2);
      // WebGL refuses BC blocks unless 4-aligned.
      const bool refused = !native && slot >= kCases / 2 && BasisDemand::bc_family(family);
      const bool takes_block = block_first && family != 0 && (gpu & (1u << family)) != 0 && !refused;
      out.block_up_to[slot] = takes_block ? limit : 0;
    }
    return out;
  }
  bool needs(const Image &image) const { return image.side > block_up_to[image.block_case]; }
  void unite(const DecodedDemand &other) {
    for (std::size_t i = 0; i < kCases; ++i) block_up_to[i] = std::min(block_up_to[i], other.block_up_to[i]);
    viewers = viewers || other.viewers;
  }
  // Whether it needs every payload `other` does.
  bool covers(const DecodedDemand &other) const {
    DecodedDemand both = *this;
    both.unite(other);
    return both == *this;
  }
  bool operator==(const DecodedDemand &) const = default;

 private:
  static constexpr std::array<std::uint32_t, kCases> unlimited() {
    std::array<std::uint32_t, kCases> out{};
    out.fill(kNoLimit);
    return out;
  }
};

inline BasisDemand BasisDemand::from_hello(std::string_view encodings, std::string_view gpu_formats,
                                           std::string_view receiver_kind,
                                           std::string_view generated) {
  const bool astc = generated == "astc";
  const std::uint32_t limit = astc ? astc_limit(encodings) : kNoLimit;
  bool prefer_block = false;
  while (!encodings.empty()) {
    const auto encoding = next_offer(encodings);
    if (encoding == "decoded") return {};
    if (encoding == "block") prefer_block = true;
    if (encoding != generated) continue;

    std::uint16_t gpu = 0;
    bool has_bc = false;
    while (!gpu_formats.empty()) {
      const auto family = block_case(next_offer(gpu_formats));
      if (family == 0) continue;
      gpu |= static_cast<std::uint16_t>(1u << family);
      has_bc = has_bc || bc_family(family);
    }
    // An ASTC variant has no transcoder to fall back on.
    if (astc && (gpu & (1u << block_case("astc"))) == 0) return {};
    BasisDemand demand;
    for (std::size_t slot = 0; slot < kCases; ++slot) {
      const auto family = slot % kBlockCases;
      const bool unaligned = slot >= kBlockCases;
      // The web export's loader cannot retarget a BC transcode. The canvas worker
      // filters out BC targets at this size and can still take UASTC.
      if (!astc && unaligned && has_bc && receiver_kind == "web-export") continue;
      const bool refused_block = unaligned && bc_family(family) && receiver_kind != "native";
      if (prefer_block && (gpu & (1u << family)) && !refused_block) continue;
      demand.full[slot] = limit;
    }
    // Over the limit the viewer can upload no original block either. A limit under 4096 leaves
    // it the decoded image.
    if (limit >= astc::kReducedSide) demand.reduced_over = limit;
    return demand;
  }
  return {};
}

}  // namespace grc::rs

#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace grc::rs {

struct PayloadCopy;

// One bit per offered block family (including no block), for aligned and unaligned
// level zero. The hub unions the cases of its accepted active hellos.
struct BasisDemand {
 private:
  static constexpr std::string_view kBlockFamilies[] = {"", "s3tc", "bptc", "rgtc", "etc2", "astc"};
  static constexpr std::size_t kBlockCases = sizeof(kBlockFamilies) / sizeof(kBlockFamilies[0]);

 public:
  static constexpr std::size_t kCases = 2 * kBlockCases;
  std::uint16_t cases = 0;

  // `generated`: the encoding the host makes (`uastc` or `astc`).
  static BasisDemand from_hello(std::string_view encodings, std::string_view gpu_formats,
                                std::string_view receiver_kind, std::string_view generated = "uastc");
  // The bit of the case an image falls in.
  static std::uint16_t case_of(const PayloadCopy &copy);
  bool wants(const PayloadCopy &copy) const { return cases != 0 && (cases & case_of(copy)) != 0; }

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
};

inline BasisDemand BasisDemand::from_hello(std::string_view encodings, std::string_view gpu_formats,
                                           std::string_view receiver_kind,
                                           std::string_view generated) {
  const auto next_offer = [](std::string_view &list) {
    const auto comma = list.find(',');
    const auto token = list.substr(0, comma);
    list = comma == std::string_view::npos ? std::string_view{} : list.substr(comma + 1);
    return token;
  };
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
    if (generated == "astc" && (gpu & (1u << block_case("astc"))) == 0) return {};
    BasisDemand demand;
    for (std::size_t slot = 0; slot < kCases; ++slot) {
      const auto family = slot % kBlockCases;
      const bool unaligned = slot >= kBlockCases;
      // The web export's loader cannot retarget a BC transcode. The canvas worker
      // filters out BC targets at this size and can still take UASTC.
      if (generated == "uastc" && unaligned && has_bc && receiver_kind == "web-export") continue;
      const bool refused_block = unaligned && bc_family(family) && receiver_kind != "native";
      if (prefer_block && (gpu & (1u << family)) && !refused_block) continue;
      demand.cases |= static_cast<std::uint16_t>(1u << slot);
    }
    return demand;
  }
  return {};
}

}  // namespace grc::rs

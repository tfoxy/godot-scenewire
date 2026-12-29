// Dummy storage returns RID() before it knows whether a skeleton is 2D or 3D.
// Replace that result only. All later calls (including getters and free) go to
// the dummy unchanged. As for CanvasTexture, no RID_Alloc owns a high-bit index.
#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <string_view>

namespace grc::rs {

class SkeletonShim {
 public:
  static constexpr std::uint64_t kTag = 0x47524353ull;  // GRCS
  static constexpr std::uint64_t kIndexBase = 0x80000000ull;

  static bool validate(std::string_view mode, std::string_view display, std::string *why) {
    if (mode.empty() || mode == "off") return true;
    if (mode != "synthesize") {
      *why = "GRC_HEADLESS_SKELETONS must be off or synthesize";
      return false;
    }
    if (display == "headless") return true;
    *why = "skeleton-shim-not-headless";
    return false;
  }

  void configure(bool enabled) {
    synthesized_ = 0;
    enabled_ = enabled;
  }
  bool armed() const { return enabled_; }
  std::uint64_t synthesized() const { return synthesized_; }

  std::uint64_t on_create(std::uint64_t engine_rid) {
    if (engine_rid || !enabled_) return engine_rid;
    // Live IDs can outlast the stream that created them. Never recycle one,
    // even on exhaustion of the private index space.
    const auto index = next_++;
    if (index > 0xffffffffull) return engine_rid;
    ++synthesized_;
    return (kTag << 32) | index;
  }

 private:
  inline static std::atomic<std::uint64_t> next_{kIndexBase};
  std::atomic<bool> enabled_{false};
  std::atomic<std::uint64_t> synthesized_{0};
};

inline SkeletonShim &skeleton_shim() {
  static SkeletonShim shim;
  return shim;
}

}  // namespace grc::rs

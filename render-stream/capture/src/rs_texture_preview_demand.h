// Immutable inputs from a granted connection's already published state.
#ifndef GRC_RS_TEXTURE_PREVIEW_DEMAND_H
#define GRC_RS_TEXTURE_PREVIEW_DEMAND_H
#include "rs_texture_preview.h"
#include "rs_captured.h"
#include <map>
#include <set>
#include <tuple>
#include <vector>

namespace grc::rs {
struct PreviewKey {
  std::string hash;
  rs2::PreviewRegion region;
  std::uint32_t size = 0;
  bool operator<(const PreviewKey &o) const { return std::tie(hash, region, size) < std::tie(o.hash, o.region, o.size); }
};
struct PreviewSource {
  PayloadPtr body;
  std::uint32_t id = 0;
  std::uint64_t rid = 0, version = 0, published_frame = 0;
  std::string hash, format;
  std::uint32_t width = 0, height = 0, logical_width = 0, logical_height = 0;
};
struct PreviewDemand {
  std::map<PreviewKey, std::vector<PreviewSource>> requests;
  std::set<std::string> retained;
};
struct PreviewCounters {
  std::uint64_t demand_rebuilds = 0;
  std::uint64_t computed = 0, cache_hits = 0, records_sent = 0, bytes_sent = 0, stale_dropped = 0;
  std::vector<std::uint64_t> compute_us;
};
}  // namespace grc::rs
#endif

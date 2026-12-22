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
  // Changes whenever `retained` does. Zero makes no claim, so the producer always rechecks.
  std::uint64_t retained_revision = 0;
};
struct PreviewCounters {
  std::uint64_t demand_rebuilds = 0;
  // Texture bodies looked up in a published payload map, and requests the producer examined.
  std::uint64_t body_lookups = 0, requests_examined = 0;
  // Changes to the producer's in-flight keys, walks over every region draw or open region of a
  // connection outside a demand rebuild, and connections consulted while rebuilding demand.
  std::uint64_t pending_updates = 0, region_walks = 0, connection_visits = 0;
  std::uint64_t computed = 0, cache_hits = 0, records_sent = 0, bytes_sent = 0, stale_dropped = 0;
  std::vector<std::uint64_t> compute_us;
};
}  // namespace grc::rs
#endif

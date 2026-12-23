// Previews taken from a texture's block body or made while its pixels were at hand
// (rs_texture_source.h). The decoder here is a stand-in; rs_texture_strip_godot runs the engine's.
#include <chrono>
#include <filesystem>

#include "rs_texture_source_fixture.h"

namespace {
struct Run {
  std::map<PreviewKey, TexturePreview> offered;
  unsigned submissions = 0;
  PreviewCounters counters;
  Run(const Texture &t, const std::vector<std::pair<rs2::PreviewRegion, std::uint32_t>> &keys, TextureCache *cache = nullptr) {
    PreviewDemand demand;
    demand.retained.insert(t.copy.hash);
    for (const auto &[region, size] : keys) demand.requests[{t.copy.hash, region, size}].push_back(t.source());
    TexturePreviewProducer producer(cache, [this](std::function<void()> f) { ++submissions; f(); return true; });
    for (std::uint64_t frame = 2; frame < 4; ++frame) {
      producer.service_previews(frame, 1, [&]() -> const PreviewDemand & { return demand; },
          [](PreviewSource &) { return true; },
          [this](const PreviewKey &k, const TexturePreview &p) { offered[k] = p; return true; }, &counters);
    }
  }
  bool equals(const Texture &t) const {
    bool same = true;
    for (const auto &[key, got] : offered) {
      TexturePreview want;
      same = same && texture_preview(t.pixels.data(), t.pixels.size(), kRgba8, std::uint32_t(t.copy.width),
          std::uint32_t(t.copy.height), key.size, key.region, &want) &&
          want.width == got.width && want.height == got.height && want.rgba == got.rgba;
    }
    return same;
  }
};
rs2::PreviewRegion box(std::uint32_t x, std::uint32_t y, std::uint32_t w, std::uint32_t h) {
  return std::array<std::uint32_t, 4>{x, y, w, h};
}
RestStats::Inflate preview_inflates() { return rest_stats().inflate[std::size_t(InflateSite::Preview)]; }

void regions_come_from_strips() {
  for (const auto &[w, h] : {std::pair{256u, 512u}, {253u, 509u}, {5u, 3u}}) {
    Texture t(w, h);
    reset_rest_stats();
    std::vector<std::pair<rs2::PreviewRegion, std::uint32_t>> keys = {{std::nullopt, 32}};
    if (h > 100) for (std::uint32_t y : {0u, 3u, 77u, h - 1}) keys.push_back({box(1, y, w - 2, 1), 16});
    Run run(t, keys);
    EXPECT(run.offered.size() == keys.size());
    EXPECT(run.equals(t));
    // The decoded body was never inflated.
    EXPECT(preview_inflates().identity_bytes <= t.copy.block_bytes->identity_size());
  }
  // Only the rows a region reads, and rows two regions share only once.
  Texture t(256, 512);
  Run run(t, {{box(0, 8, 16, 8), 16}, {box(32, 12, 16, 8), 16}, {box(0, 400, 256, 4), 16}});
  EXPECT(run.equals(t) && run.offered.size() == 3);
  EXPECT(decoded_rows == 12 + 4 && decodes == 2);
}

void block_front_only() {
  Texture t(1024, 1024);
  reset_rest_stats();
  Run run(t, {{box(0, 0, 64, 16), 16}});
  EXPECT(run.equals(t));
  EXPECT(preview_inflates().identity_bytes < t.copy.block_bytes->identity_size());
}

void other_sources_keep_the_body() {
  Texture astc(64, 64, kAstc);
  Run a(astc, {{box(0, 0, 32, 32), 16}});
  EXPECT(a.equals(astc) && a.offered.size() == 1 && decodes == 0);
  Texture gone(64, 64);
  gone.copy.block_bytes.reset();
  Run b(gone, {{box(0, 0, 32, 32), 16}, {std::nullopt, 32}});
  EXPECT(b.equals(gone) && b.offered.size() == 2 && decodes == 0);
  Texture refused(64, 64);
  set_block_decoder([](const DecodedShape &, const std::uint8_t *, std::size_t) { return DecodedPixels{}; });
  Run c(refused, {{box(0, 0, 32, 32), 16}});
  EXPECT(c.equals(refused) && c.offered.size() == 1);
  set_block_decoder(&fake_decode);
}

void pages_from_the_job() {
  set_preview_page_sizes(std::uint64_t(1) << 31 | std::uint64_t(1) << 15);
  Texture t(253, 509);
  EXPECT(t.body->coded() && t.body->decoded_from->previews && t.body->decoded_from->previews->sizes.size() == 2);
  reset_rest_stats();
  Run run(t, {{std::nullopt, 32}, {std::nullopt, 16}});
  EXPECT(run.offered.size() == 2 && run.equals(t));
  EXPECT(run.submissions == 0 && decodes == 0 && preview_inflates().count == 0);
  Run later(t, {{std::nullopt, 64}});  // a size nobody wanted when the texture was made
  EXPECT(later.offered.size() == 1 && later.equals(t) && later.submissions == 1);
  RestCensus census;
  std::unordered_set<const void *> seen;
  census.add(t.body, &seen);
  EXPECT(census.preview_bytes == t.body->decoded_from->previews->bytes() && census.preview_bytes > 0);
  Texture sync(64, 64, kDxt5, false);
  EXPECT(!sync.body->decoded_from->previews);
  // The persistent cache still gets the page.
  const auto dir = std::filesystem::temp_directory_path() / ("rs-texture-source-" + std::to_string(std::random_device{}()));
  TextureCache cache;
  std::string error;
  CacheConfig config;
  config.dir = dir.string();
  EXPECT(cache.open(config, &error));
  Run stored(t, {{std::nullopt, 32}}, &cache);
  EXPECT(stored.equals(t) && stored.submissions == 1 && decodes == 0);
  Run hit(t, {{std::nullopt, 32}}, &cache);
  EXPECT(hit.equals(t) && hit.counters.cache_hits >= 1);
  cache.close();
  std::filesystem::remove_all(dir);
  set_preview_page_sizes(0);
  Texture none(64, 64);
  EXPECT(!none.body->decoded_from->previews);
}

void bench() {
  Texture t(4096, 4096, kDxt5, false);
  set_preview_page_sizes(std::uint64_t(1) << 31);
  const auto ms = [](auto &&work) {
    const auto t0 = std::chrono::steady_clock::now();
    work();
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
  };
  const DecodedShape shape{kDxt5, kRgba8, 4096, 4096, false};
  const double page = ms([&] { make_page_previews(t.pixels.data(), t.pixels.size(), shape); });
  const double inflate = ms([&] { identity_of(t.body, InflateSite::Preview); });
  const double block = ms([&] { identity_of(t.copy.block_bytes, InflateSite::Preview); });
  std::printf("4096x4096: page preview from pixels %.1f ms; inflate decoded %.1f ms, block %.1f ms\n", page, inflate, block);
  set_preview_page_sizes(0);
}
}  // namespace

int main(int argc, char **) {
  set_rest_config({RestCoding::Zstd, false, RestCoding::Identity});
  set_block_decoder(&fake_decode);
  regions_come_from_strips();
  block_front_only();
  other_sources_keep_the_body();
  pages_from_the_job();
  if (argc > 1) bench();
  std::printf("%d passed, %d failed\n", passed.load(), failed.load());
  return failed != 0;
}

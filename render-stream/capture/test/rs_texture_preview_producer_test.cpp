#include "rs_texture_preview_producer.h"
#include "rs_texture_payload.h"
#include "rs_payload_rest.h"
#include "rs_sha256.h"
#include <cstdio>
#include <filesystem>

using namespace grc::rs;
namespace {
int passed = 0, failed = 0;
#define EXPECT(c) do { if (c) ++passed; else { ++failed; std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); } } while (0)
struct Fixture {
  PreviewDemand demand;
  PreviewCounters counters;
  std::vector<std::function<void()>> queue;
  std::vector<std::pair<PreviewKey, TexturePreview>> offered;
  std::vector<std::string> logs;
  bool valid = true;
  bool accepts_offer = true;
  std::set<std::uint32_t> stale_ids;
  unsigned queries = 0, submissions = 0;
  PreviewSource source;
  Fixture() {
    set_rest_config({RestCoding::Zstd, false, RestCoding::Identity});
    std::vector<std::uint8_t> pixels(64 * 32 * 4);
    for (unsigned y = 0; y < 32; ++y) for (unsigned x = 0; x < 64; ++x) {
      const auto i = (y * 64 + x) * 4;
      pixels[i] = std::uint8_t(x); pixels[i + 1] = std::uint8_t(y); pixels[i + 2] = 100; pixels[i + 3] = 255;
    }
    auto bytes = encode_payload(5, 64, 32, false, pixels.data(), pixels.size());
    source.body = std::make_shared<const PayloadBytes>(bytes);
    source.hash = grc::sha256_hex(bytes.data(), bytes.size());
    code_at_rest(&source.body);
    source.id = 1; source.version = 7; source.published_frame = 10;
    source.format = "RGBA8"; source.width = 64; source.height = 32;
    source.logical_width = 128; source.logical_height = 96;
    demand.retained.insert(source.hash);
  }
  void page(unsigned n) { demand.requests[PreviewKey{source.hash, std::nullopt, n}].push_back(source); }
  void region(unsigned x, unsigned y, unsigned w, unsigned h, unsigned n = 32) {
    demand.requests[PreviewKey{source.hash, std::array<std::uint32_t,4>{x,y,w,h}, n}].push_back(source);
  }
  TexturePreviewProducer::Submit submit() { return [this](std::function<void()> f) { ++submissions; queue.push_back(std::move(f)); return true; }; }
  void service(TexturePreviewProducer &p, std::uint64_t frame, std::uint64_t epoch, std::uint64_t publication = 0) {
    p.service_previews(frame, epoch, [this]() -> const PreviewDemand & { ++queries; return demand; },
        [this](PreviewSource &s) { return valid && !stale_ids.count(s.id) && s.version == source.version && s.hash == source.hash; },
        [this](const PreviewKey &k, const TexturePreview &v) {
          if (!accepts_offer) return false;
          offered.emplace_back(k,v); return true;
        }, &counters, [this](const std::string &line) { logs.push_back(line); }, publication);
  }
  void complete() { auto jobs = std::move(queue); queue.clear(); for (auto &j : jobs) j(); }
};
std::uint64_t inflates() { return rest_stats().inflate[static_cast<unsigned>(InflateSite::Preview)].count; }
void ungranted() {
  Fixture f;
  TexturePreviewProducer p(nullptr, f.submit());
  for (unsigned frame = 1; frame < 20; ++frame) f.service(p, frame, 0);
  EXPECT(!p.started()); EXPECT(f.queue.empty()); EXPECT(f.queries == 0);
  EXPECT(f.counters.computed == 0 && f.counters.bytes_sent == 0 && f.offered.empty());
}
void publication_frame() {
  Fixture f; f.page(32);
  TexturePreviewProducer p(nullptr, f.submit());
  f.service(p, 10, 1);
  EXPECT(!p.started() && f.queue.empty() && f.offered.empty());
  f.service(p, 11, 1);
  EXPECT(p.started() && f.queue.size() == 1);
  f.complete(); f.service(p, 12, 1);
  EXPECT(f.offered.size() == 1);
}
void publication_retry() {
  Fixture f; f.page(32); f.valid = false;
  TexturePreviewProducer p(nullptr, f.submit());
  f.service(p, 11, 1, 1);
  EXPECT(f.queries == 1 && f.queue.empty());
  f.valid = true;
  f.service(p, 12, 1, 1);
  EXPECT(f.queries == 1 && f.queue.empty());
  f.service(p, 13, 1, 2);
  EXPECT(f.queries == 2 && f.queue.size() == 1);
  f.service(p, 14, 1, 3);
  EXPECT(f.queries == 2 && f.queue.size() == 1);
  f.complete(); f.accepts_offer = false;
  f.service(p, 15, 1, 3);
  EXPECT(f.queries == 3 && f.offered.empty() && p.cached() == 1);
  f.accepts_offer = true;
  f.service(p, 16, 1, 3);
  EXPECT(f.queries == 3 && f.offered.empty());
  f.service(p, 17, 1, 4);
  EXPECT(f.queries == 4 && f.offered.size() == 1 && f.counters.cache_hits == 1);
}
void unchanged_demand_visits() {
  Fixture f; f.demand.retained_revision = 1;
  f.page(32); f.source.id = 2; f.region(32,0,32,32); f.source.id = 3; f.region(0,0,32,32);
  f.stale_ids = {3};
  TexturePreviewProducer p(nullptr, f.submit());
  f.service(p, 11, 1, 1);
  EXPECT(f.counters.requests_examined == 3 && f.submissions == 1);
  // Only the unavailable request is examined again, and only on a new publication.
  f.service(p, 12, 1, 1); EXPECT(f.counters.requests_examined == 3);
  f.service(p, 13, 1, 2); EXPECT(f.counters.requests_examined == 4 && f.submissions == 1);
  f.stale_ids.clear();
  f.service(p, 14, 1, 3); EXPECT(f.counters.requests_examined == 5 && f.submissions == 2);
  EXPECT(f.counters.pending_updates == 3);
  f.service(p, 15, 1, 4); EXPECT(f.counters.requests_examined == 5);
  f.complete(); f.service(p, 16, 1, 4);
  EXPECT(f.offered.size() == 3 && p.cached() == 3 && f.counters.pending_updates == 6);
  // The retained names decide eviction whenever their revision moves.
  f.demand.requests.clear(); f.demand.retained.clear(); ++f.demand.retained_revision;
  f.service(p, 17, 2, 4); EXPECT(p.cached() == 0);
}
void refused_submission() {
  Fixture f; f.page(32);
  bool refuse = true;
  TexturePreviewProducer p(nullptr, [&](std::function<void()> work) {
    if (refuse) return false;
    f.queue.push_back(std::move(work)); return true;
  });
  f.service(p, 11, 1, 1); refuse = false;
  f.service(p, 12, 1, 1); EXPECT(f.queue.empty());
  f.service(p, 13, 1, 2); EXPECT(f.queue.size() == 1);
}
void batching_and_cache(TextureCache *cache) {
  Fixture f; f.page(16); f.page(64); f.region(125,93,3,3);
  TexturePreviewProducer p(cache, f.submit());
  const auto before = inflates();
  f.service(p, 11, 1);
  EXPECT(p.started()); EXPECT(f.queue.size() == 1); EXPECT(f.offered.empty());
  f.service(p, 12, 1); EXPECT(f.queries == 1 && f.queue.size() == 1);
  f.complete(); EXPECT(inflates() == before + 1); EXPECT(f.offered.empty());
  f.service(p, 14, 1);
  EXPECT(f.offered.size() == 3); EXPECT(f.counters.computed == 3 && f.counters.cache_hits == 0);
  EXPECT(f.counters.compute_us.size() == 3); EXPECT(p.cached() == 3);
  EXPECT(f.logs.size() == 3 && f.logs[0].find("publication_frames=4") != std::string::npos);
  EXPECT(f.offered[0].second.width == 16 && f.offered[0].second.height == 8);
  EXPECT(f.offered[1].second.width == 64 && f.offered[1].second.height == 32);
  // The logical edge box [125,93,3,3] maps to physical [62,31,2,1].
  const auto &r = f.offered[2].second;
  EXPECT(r.width == 2 && r.height == 1);
  bool found_edge = false;
  for (std::size_t i = 0; i < r.rgba.size(); i += 4) if (r.rgba[i + 3]) {
    found_edge = true; EXPECT((r.rgba[i] == 62 || r.rgba[i] == 63) && r.rgba[i + 1] == 31);
  }
  EXPECT(found_edge);
  f.service(p, 15, 2);
  EXPECT(f.queue.empty() && f.offered.size() == 6 && f.counters.cache_hits == 3);
  EXPECT(inflates() == before + 1);
  f.demand = {}; f.service(p, 16, 3); EXPECT(p.cached() == 0);
}
void per_key_geometry() {
  Fixture f;
  f.source.logical_width = 64; f.source.logical_height = 32;
  f.page(32);
  f.source.id = 2; f.source.logical_width = 128; f.source.logical_height = 64;
  f.region(32,0,32,32);
  TexturePreviewProducer p(nullptr, f.submit());
  const auto before = inflates();
  f.service(p, 11, 1); EXPECT(f.queue.size() == 1);
  f.complete(); f.service(p, 12, 1);
  EXPECT(inflates() == before + 1);
  EXPECT(f.offered.size() == 2);
  std::vector<std::uint8_t> crop;
  for (unsigned y = 0; y < 16; ++y) for (unsigned x = 16; x < 32; ++x)
    crop.insert(crop.end(), {std::uint8_t(x),std::uint8_t(y),100,255});
  TexturePreview expected;
  EXPECT(texture_preview(crop.data(),crop.size(),5,16,16,32,std::nullopt,&expected));
  if (f.offered.size() == 2) {
    const auto &region = f.offered[1].second;
    EXPECT(region.width == expected.width && region.height == expected.height && region.rgba == expected.rgba);
  }
}
void per_key_stale() {
  for (const auto stale_id : {1u,2u}) {
    Fixture f; f.page(32); f.source.id = 2; f.region(32,0,32,32);
    TexturePreviewProducer p(nullptr,f.submit());
    f.service(p,11,1); f.complete(); f.stale_ids.insert(stale_id);
    f.service(p,12,1);
    EXPECT(f.offered.size() == 1 && f.counters.stale_dropped == 1 && p.cached() == 1);
    if (f.offered.size() == 1) EXPECT(bool(f.offered[0].first.region) == (stale_id == 1));
  }
}
void warm(TextureCache *cache) {
  Fixture f; f.page(16); f.page(64);
  TexturePreviewProducer p(cache, f.submit());
  const auto before = inflates();
  f.service(p, 11, 1); f.complete(); f.service(p, 12, 1);
  EXPECT(f.offered.size() == 2 && f.counters.cache_hits == 2 && f.counters.computed == 0);
  EXPECT(inflates() == before);
}
void stale() {
  for (unsigned mode = 0; mode < 3; ++mode) {
    Fixture f; f.page(32); f.region(10,10,20,20);
    TexturePreviewProducer p(nullptr, f.submit());
    f.service(p, 11, 1); f.complete();
    if (mode == 0) ++f.source.version;
    if (mode == 1) f.source.hash = std::string(64, 'f');
    if (mode == 2) f.demand.retained.clear();
    f.service(p, 12, 1);
    EXPECT(f.counters.stale_dropped == 2 && f.offered.empty()); EXPECT(p.cached() == 0); EXPECT(f.queue.empty());
  }
}
void unsupported_format() {
  Fixture f;
  FormatPolicy policy; std::string error;
  EXPECT(parse_format_policy(nullptr, &policy, &error));
  enable_short_float_formats(&policy);
  EXPECT(format_permitted(policy, 8, 1));
  EXPECT(!texture_preview_format_supported(8));
  std::vector<std::uint8_t> pixels(64 * 4, 0);
  const auto bytes = encode_payload(8, 64, 1, false, pixels.data(), pixels.size());
  f.source.body = std::make_shared<const PayloadBytes>(bytes);
  f.source.hash = grc::sha256_hex(bytes.data(), bytes.size());
  code_at_rest(&f.source.body);
  f.source.format = "RF"; f.source.height = f.source.logical_height = 1;
  f.source.logical_width = 64;
  f.demand.retained = {f.source.hash}; f.page(32);
  TexturePreviewProducer p(nullptr, f.submit());
  const auto before = inflates();
  for (unsigned frame = 11; frame <= 15; ++frame) { f.service(p, frame, 1); f.complete(); }
  EXPECT(f.submissions == 0);
  EXPECT(inflates() == before);
  EXPECT(!p.started());
  EXPECT(f.offered.empty() && f.counters.computed == 0 && p.cached() == 0);
}
void failed_source() {
  for (unsigned recovery = 0; recovery < 4; ++recovery) {
    Fixture f;
    const auto good_body = f.source.body;
    const std::vector<std::uint8_t> pixels(64 * 32 * 4);
    auto bytes = encode_payload(5, 64, 32, false, pixels.data(), pixels.size());
    bytes.pop_back();  // Valid compressed storage, truncated GRT1 payload.
    f.source.body = std::make_shared<const PayloadBytes>(bytes);
    code_at_rest(&f.source.body);
    f.page(32);
    TexturePreviewProducer p(nullptr, f.submit());
    const auto before = inflates();
    for (unsigned frame = 11; frame <= 15; ++frame) { f.service(p, frame, 1); f.complete(); }
    EXPECT(f.submissions == 1);
    EXPECT(inflates() == before + 1);
    EXPECT(f.offered.empty() && f.counters.computed == 0 && p.cached() == 0);
    // A demand epoch change alone must not retry the same failed source.
    f.service(p, 16, 2); f.complete();
    EXPECT(f.submissions == 1 && inflates() == before + 1);
    // Each source identity component permits a retry; leaving demand forgets failures too.
    if (recovery == 0) ++f.source.version;
    if (recovery == 1) ++f.source.id;
    if (recovery == 2) ++f.source.rid;
    if (recovery == 3) {
      const auto retained = f.demand.retained;
      f.demand.retained.clear(); f.service(p, 16, 3);
      f.demand.retained = retained;
    }
    f.source.body = good_body;
    f.demand.requests.clear(); f.page(32);
    f.service(p, 17, 4);
    EXPECT(f.submissions == 2 && f.queue.size() == 1);
    f.complete(); f.service(p, 18, 4);
    EXPECT(inflates() == before + 2);
    EXPECT(f.offered.size() == 1 && f.counters.computed == 1 && p.cached() == 1);
  }
}
void pool() {
  Fixture f; f.page(32);
  TexturePreviewProducer p(nullptr);
  f.service(p, 11, 1); p.stop(); f.service(p, 12, 1);
  EXPECT(f.offered.size() == 1 && f.counters.computed == 1);
}
void mapping() {
  using R = std::array<std::uint32_t,4>;
  EXPECT(!preview_physical_region(std::nullopt,128,96,64,32));
  EXPECT((preview_physical_region(R{125,93,3,3},128,96,64,32) == R{62,31,2,1}));
  EXPECT((preview_physical_region(R{1,1,1,1},3,3,8,5) == R{2,1,4,3}));
  EXPECT((preview_physical_region(R{127,95,1,1},128,96,1,1) == R{0,0,1,1}));
  EXPECT((preview_physical_region(R{0,0,128,96},128,96,64,32) == R{0,0,64,32}));
}
}
int main() {
  const std::filesystem::path dir = GRC_TEST_TMP_DIR;
  std::filesystem::remove_all(dir);
  TextureCache cache; std::string error;
  EXPECT(cache.open({dir.string(), 0}, &error));
  ungranted(); publication_frame(); publication_retry(); unchanged_demand_visits(); refused_submission(); mapping(); batching_and_cache(&cache); warm(&cache); per_key_geometry(); per_key_stale(); stale(); unsupported_format(); failed_source(); pool();
  cache.close(); std::filesystem::remove_all(dir);
  std::printf("%d passed, %d failed\n", passed, failed);
  return failed ? 1 : 0;
}

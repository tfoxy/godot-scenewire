#include "rs_once_hold.h"
#include "rs_once_wire_test.h"
// Unit tests for the texture worker pool and the publication hold-back (src/rs_texture_worker.*),
// with no engine: a fake "worker" fills each job with
// the bytes and hash the synchronous path would have produced. The engine half (the duplicate,
// Image::decompress on a worker) runs only inside Godot (run-gate8.sh g8t, the workers legs).
//
// The property under test: a mirror and a hook log fed predictions plus jobs resolve, once the
// jobs finish, to exactly what the synchronous copies give -- snapshot for snapshot (the full
// transaction's bytes), line for line -- and nothing that names a pending hash is published.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <future>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "rs2_codec.h"
#include "rs2_diff.h"
#include "rs_file.h"
#include "rs_mirror.h"
#include "rs_payload_rest.h"
#include "rs_records.h"
#include "rs_resource_log.h"
#include "rs_sha256.h"
#include "rs_shader_payload.h"
#include "rs_texture_basis.h"
#include "rs_texture_cache.h"
#include "rs_texture_payload.h"
#include "rs_texture_worker.h"
#include "test_paths.h"

namespace {

using grc::rs::Captured;
using grc::rs::HeldSnapshot;
using grc::rs::HoldBack;
using grc::rs::Mirror;
using grc::rs::PayloadCopy;
using grc::rs::PayloadPtr;
using grc::rs::TextureJob;
using grc::rs::TextureJobPtr;
using grc::rs::TextureWorkerConfig;
using grc::rs::TextureWorkerPool;

int g_failures = 0;

void check(bool condition, const char *what) {
  if (!condition) {
    std::fprintf(stderr, "FAIL %s\n", what);
    ++g_failures;
  }
}

constexpr std::uint64_t kRootViewport = 0x1000;
constexpr std::uint64_t kRootCanvas = 0x2000;
constexpr grc::rs2::Xform kRootXform = {1, 0, 0, 1, 0, 0};
constexpr grc::rs2::Color4 kRed = {1, 0, 0, 1};
constexpr grc::rs2::Rect4 kRect = {0, 0, 96, 64};

// The synchronous path's copy of a w x h RGBA8 image filled with `value`.
PayloadCopy sync_copy(std::int64_t w, std::int64_t h, std::uint8_t value, PayloadPtr *bytes) {
  const std::vector<std::uint8_t> data(static_cast<std::size_t>(w * h * 4), value);
  PayloadCopy copy;
  copy.status = "ok";
  copy.format = 5;
  copy.width = w;
  copy.height = h;
  copy.mipmaps_known = true;
  copy.mipmaps = false;
  copy.data_bytes = static_cast<std::int64_t>(data.size());
  auto payload = std::make_shared<grc::rs::PayloadBytes>(
      grc::rs::encode_payload(5, w, h, false, data.data(), data.size()));
  copy.payload_bytes = static_cast<std::int64_t>(payload->size());
  copy.hash = grc::sha256_hex(payload->data(), payload->size());
  copy.copy_ns = 11;
  copy.hash_ns = 22;
  *bytes = payload;
  return copy;
}

// The hook's prediction of the same copy: every fact, no content.
PayloadCopy predicted(const PayloadCopy &sync) {
  PayloadCopy p = sync;
  p.hash.clear();
  p.copy_ns = -1;
  p.hash_ns = -1;
  p.worker = true;
  p.hook_ns = 5;
  p.dup_ns = 1;
  return p;
}

std::vector<std::uint8_t> full_bytes(const Captured &c) {
  return grc::rs2::encode_transaction(grc::rs2::make_full(c.state));
}

void drawing_item(Mirror *m, std::uint64_t item, std::uint64_t tex, std::uint64_t frame) {
  m->canvas_item_create(item, frame);
  m->set_parent(item, kRootCanvas, frame);
  m->set_draw_index(item, static_cast<std::int32_t>(item), frame);
  m->add_texture_rect(item, kRect, tex, false, kRed, false, frame);
}

void test_live_basis_without_hello() {
  using namespace grc::rs;
  BasisConfig config;
  config.min_px = 1;
  texture_delivery_set_basis(true, config);
  Mirror mirror;
  mirror.set_root(kRootViewport, kRootCanvas, kRootXform);
  int submitted = 0;
  mirror.set_basis_submit([&](const BasisJobPtr &) {
    ++submitted;
    return true;
  }, true);
  PayloadPtr bytes;
  const auto copy = sync_copy(16, 16, 51, &bytes);
  mirror.texture_2d_create(400, copy, bytes, 1);
  drawing_item(&mirror, 600, 400, 1);
  mirror.service_basis(true, false);
  check(submitted == 0, "live-only Basis does not submit before a hello");
  check(mirror.snapshot(1, 1).payloads.count(copy.hash) == 1,
        "decoded publication is independent of Basis demand");
  texture_delivery_set_basis(false, BasisConfig());
}

void test_basis_lookup_only(bool live_only) {
  using namespace grc::rs;
  const std::string dir = grc::test::temp_directory("grc-basis-lookup");
  std::string error;
  check(texture_cache().open({dir, 0}, &error), "open Basis cache");
  check(!texture_encode_pool().start(kMaxEncodeWorkers + 1, 0) &&
            texture_encode_pool().start(kMaxTextureWorkers + 1, 0),
        "the encode pool supports more workers than the decode pool and refuses an excessive count");
  texture_encode_pool().stop();

  PayloadPtr warm_bytes, cold_bytes;
  auto warm = sync_copy(8, 8, 71, &warm_bytes);
  auto cold = sync_copy(8, 8, 37, &cold_bytes);
  warm.source_key = warm.hash;
  const PageBytes blocks(32, 0x5A);
  cold.block_bytes = std::make_shared<PayloadBytes>(
      encode_payload(17, 8, 8, false, blocks.data(), blocks.size()));  // DXT1
  cold.block_hash = grc::sha256_hex(cold.block_bytes->data(), cold.block_bytes->size());
  cold.block_format = "DXT1";
  cold.block_payload_bytes = static_cast<std::int64_t>(cold.block_bytes->size());
  cold.source_key = cold.block_hash;
  BasisJob seed(1, 1, warm.hash, warm_bytes, "RGBA8", 8, 8, false, warm.source_key);
  run_basis_job(&seed, BasisConfig());
  check(seed.outcome().ok && texture_cache().stats().entries == 1, "encode one warm cache entry");

  BasisConfig config;
  config.astc_opacity = true;
  config.encode_workers = 0;
  config.min_px = 1;
  texture_delivery_set_basis(true, config);
  DeliveryPolicy policy;
  policy.mode = "basis-uastc";
  texture_delivery_set_policy(policy);
  Mirror mirror;
  mirror.set_root(kRootViewport, kRootCanvas, kRootXform);
  check(texture_encode_pool().start(1, 0), "start one lookup worker");
  std::promise<void> release_worker;
  const auto worker_gate = release_worker.get_future();
  check(texture_encode_pool().submit([&worker_gate] { worker_gate.wait(); }), "block the lookup worker");
  std::vector<BasisJobPtr> submitted;
  mirror.set_basis_submit([&](const BasisJobPtr &job) {
    if (!submit_basis_job(job, config)) return false;
    submitted.push_back(job);
    return true;
  }, live_only);
  mirror.texture_2d_create(400, warm, warm_bytes, 1);
  mirror.texture_2d_create(500, cold, cold_bytes, 1);
  drawing_item(&mirror, 600, 400, 1);
  drawing_item(&mirror, 601, 500, 1);
  if (live_only) {
    mirror.service_basis(true, false);
    check(submitted.empty(), "live-only zero-worker mode does no cache lookup before a hello");
    mirror.update_live_basis_demand(BasisDemand::from_hello("block,uastc,decoded", "bptc", "gsw-canvas"));
  }
  // The only worker is blocked. A completed job here would have run inline on this thread.
  check(mirror.service_basis(true, false) == 0 && submitted.size() == 2 &&
            !submitted[0]->done() && !submitted[1]->done(),
        "service_basis leaves both lookups on the worker queue");
  const auto initial = mirror.snapshot(1, 1);
  check(initial.payloads.count(warm.hash) == 1 &&
            initial.payloads.count(seed.outcome().hash) == 0,
        "even a warm cache lookup cannot delay decoded publication");
  release_worker.set_value();
  if (live_only) {
    for (const auto &job : submitted) job->wait();
  } else {
    check(mirror.service_basis(false, true) == 0 &&
              mirror.snapshot(2, 2).payloads.count(seed.outcome().hash) == 0,
          "the wait fixture waits for the lookups and can hold the finished variant");
  }
  check(mirror.service_basis(true, false) == 1 && mirror.service_basis(true, false) == 0,
        "only the warm entry attaches a variant");
  check(mirror.basis_prepare_result(400) == BasisResult::CacheHit &&
            mirror.basis_prepare_result(500) == BasisResult::CacheMiss,
        "prepare observes a verified cache hit and a cold lookup independently");
  const auto frame = mirror.snapshot(3, 3);
  const auto payload = frame.payloads.find(seed.outcome().hash);
  check(frame.state.textures.size() == 2, "snapshot includes both textures");
  if (frame.state.textures.size() == 2 && submitted.size() == 2) {
    const auto &warm_state = frame.state.textures[0];
    const auto &cold_state = frame.state.textures[1];
    check(warm_state.hash == warm.hash && warm_state.variants.size() == 1 &&
              warm_state.variants.front().encoding == grc::rs2::VariantEncoding::Uastc &&
              warm_state.variants.front().hash == seed.outcome().hash &&
              payload != frame.payloads.end() && *payload->second == *seed.outcome().body,
          "warm texture offers decoded and the verified UASTC variant");
    const auto &opacity = submitted[0]->outcome().opacity;
    check(opacity.body != nullptr && opacity.payload_bytes >= 18 &&
              warm_state.variants.size() == 1 && !opacity.hash.empty() &&
              warm_state.variants.front().opacity_hash == opacity.hash &&
              warm_state.variants.front().opacity_payload_bytes == opacity.payload_bytes &&
              frame.payloads.count(opacity.hash) == 1,
          "a previously prepared UASTC entry gains an opacity map on lookup");
    const auto plan = plan_v11_records(&initial, frame, {opacity.payload_bytes});
    check(plan.records.size() == 1 && plan.records[0].hash == opacity.hash,
          "the newly attached UASTC proof travels with the entry");
    const auto before = texture_cache().stats();
    BasisJob cached(1, 1, warm.hash, warm_bytes, "RGBA8", 8, 8, false, warm.source_key);
    run_basis_job(&cached, config);
    const auto after = texture_cache().stats();
    check(cached.outcome().cache == "hit" && cached.outcome().opacity.hash == opacity.hash &&
              cached.outcome().opacity.body != nullptr && after.hits == before.hits + 2 &&
              after.puts == before.puts,
          "warm lookup reads both KTX2 and GOM1 from the cache");
    check(cold_state.hash == cold.hash && cold_state.variants.size() == 1 &&
              cold_state.variants.front().encoding == grc::rs2::VariantEncoding::Block,
          "cold texture offers decoded and block");
  }
  const auto stats = texture_delivery_basis_stats();
  check(stats.cache_hits == 1 && stats.encodes_run == 0 && stats.failed == 0 &&
            texture_cache().stats().entries == 2,
        "lookup-only records one hit, zero encodes, and no error on a miss");
  texture_encode_pool().stop();
  texture_delivery_set_basis(false, BasisConfig());
  texture_delivery_set_policy(DeliveryPolicy());
  texture_cache().close();
  check(grc::test::remove_tree(dir), "remove Basis cache");
}

// A mipmapped RGBA8 texture whose colour varies and whose alpha is one value.
PayloadCopy ramp_copy(int w, int h, std::uint8_t seed, std::uint8_t alpha, PayloadPtr *bytes) {
  std::vector<std::uint8_t> data;
  for (int lw = w, lh = h;; lw = std::max(1, lw / 2), lh = std::max(1, lh / 2)) {
    for (int y = 0; y < lh; ++y) {
      for (int x = 0; x < lw; ++x) {
        const auto v = static_cast<std::uint8_t>(seed + x + 2 * y);
        data.insert(data.end(), {v, static_cast<std::uint8_t>(v / 2), seed, alpha});
      }
    }
    if (lw == 1 && lh == 1) break;
  }
  PayloadCopy copy = sync_copy(w, h, 0, bytes);
  copy.mipmaps = true;
  copy.data_bytes = static_cast<std::int64_t>(data.size());
  auto payload = std::make_shared<grc::rs::PayloadBytes>(
      grc::rs::encode_payload(5, w, h, true, data.data(), data.size()));
  copy.payload_bytes = static_cast<std::int64_t>(payload->size());
  copy.hash = grc::sha256_hex(payload->data(), payload->size());
  copy.source_key = copy.hash;
  *bytes = payload;
  return copy;
}

grc::rs::BasisJobPtr run_astc(const PayloadCopy &copy, const PayloadPtr &bytes,
                              const grc::rs::BasisConfig &config,
                              grc::rs::GeneratedKind kind = grc::rs::GeneratedKind::Full) {
  auto job = std::make_shared<grc::rs::BasisJob>(1, 1, copy.hash, bytes, "RGBA8", copy.width, copy.height,
                                                 true, copy.source_key, kind);
  grc::rs::run_basis_job(job.get(), config);
  return job;
}

void test_astc_jobs() {
  using namespace grc::rs;
  const std::string dir = grc::test::temp_directory("grc-astc-jobs");
  std::string error;
  check(texture_cache().open({dir, 0}, &error), "open the ASTC cache");
  BasisConfig config;
  config.codec = GeneratedCodec::Astc;
  config.astc_opacity = true;
  config.min_px = 1;
  texture_delivery_set_basis(true, config);
  const auto encodes = [] { return texture_delivery_basis_stats().encodes_run; };

  // Cold: an ASTC_4x4 GRT1 of the entry's shape. 10x6 with mips is 6 + 2 + 1 + 1 blocks.
  PayloadPtr bytes;
  const auto copy = ramp_copy(10, 6, 40, 255, &bytes);
  BasisConfig lookup = config;
  lookup.encode_workers = 0;
  check(run_astc(copy, bytes, lookup)->outcome().lookup_miss && encodes() == 0, "a cold lookup never encodes");
  const auto cold = run_astc(copy, bytes, config);
  const auto &made = cold->outcome();
  check(made.ok && made.cache == "miss" && !made.store_failed && encodes() == 1 && made.body != nullptr &&
            made.params == "astcenc-5.3.0/4x4/ldr-linear/fastest",
        "a cold job encodes and stores");
  if (!made.ok || made.body == nullptr) return;
  const auto identity = identity_of(made.body, InflateSite::Basis);
  const std::string meta = payload_meta("ASTC_4x4", 10, 6, true, 160);
  std::vector<std::uint8_t> header;
  payload_header(meta, 160, &header);
  check(identity != nullptr && identity->size() == header.size() + 160 &&
            std::equal(header.begin(), header.end(), identity->begin()) &&
            grc::sha256_hex(identity->data(), identity->size()) == made.hash,
        "the body is the hashed ASTC_4x4 GRT1 payload");
  check(made.opacity.body != nullptr && made.opacity.payload_bytes == 18, "an opaque image gets a proof");

  // Warm, after a restart: zero encodes and the same bytes and proof.
  texture_cache().close();
  check(texture_cache().open({dir, 0}, &error) && texture_cache().stats().entries == 2, "body and proof persist");
  const auto warm = run_astc(copy, bytes, lookup);
  check(warm->outcome().ok && warm->outcome().cache == "hit" && warm->outcome().hash == made.hash &&
            *warm->outcome().body == *made.body && warm->outcome().opacity.hash == made.opacity.hash &&
            encodes() == 1,
        "a warm restart serves the same body without an encode");

  // Neither codec sees the other's entry or proof.
  BasisConfig uastc = config;
  uastc.codec = GeneratedCodec::Uastc;
  const auto ktx2 = run_astc(copy, bytes, uastc);
  check(ktx2->outcome().ok && ktx2->outcome().cache == "miss" && ktx2->outcome().hash != made.hash &&
            texture_cache().stats().entries == 4,
        "a UASTC job on the same source has its own entry and proof");
  check(run_astc(copy, bytes, uastc)->outcome().cache == "hit" &&
            run_astc(copy, bytes, lookup)->outcome().cache == "hit",
        "both stay readable");

  // A damaged file is replaced by a new encode.
  const auto file = fs_path(dir + "/sha256/" + made.hash + ".grt.zst");
  std::filesystem::resize_file(file, std::filesystem::file_size(file) - 3);
  const auto repaired = run_astc(copy, bytes, config);
  check(repaired->outcome().ok && repaired->outcome().cache == "corrupt" &&
            repaired->outcome().hash == made.hash && !repaired->outcome().store_failed &&
            run_astc(copy, bytes, lookup)->outcome().cache == "hit",
        "a corrupt entry is encoded and stored again");

  // A verified body of another shape under this key is not served.
  PayloadPtr small_bytes;
  const auto small = ramp_copy(8, 4, 40, 255, &small_bytes);
  const CacheKey small_key{small.source_key, "astc", made.params};
  check(texture_cache().put(small_key, made.hash, identity->data(), identity->size(), "grt.zst"),
        "file the wrong body");
  const auto reshaped = run_astc(small, small_bytes, config);
  check(reshaped->outcome().ok && reshaped->outcome().cache == "corrupt" &&
            reshaped->outcome().hash != made.hash && !reshaped->outcome().store_failed &&
            run_astc(small, small_bytes, lookup)->outcome().cache == "hit",
        "a body of another shape is not adopted, and the right one replaces it");
  check(run_astc(copy, bytes, lookup)->outcome().cache == "hit", "the key that body belongs to keeps it");

  // A failed encode reports an error and stores nothing.
  auto bad = std::make_shared<BasisJob>(1, 1, copy.hash, bytes, "RGBA8", 11, 6, true, std::string(64, '1'));
  run_basis_job(bad.get(), config);
  check(!bad->outcome().ok && !bad->outcome().error.empty() &&
            !texture_cache().has({std::string(64, '1'), "astc", made.params}),
        "a source of the wrong shape fails the job");
  texture_cache().close();
  texture_delivery_set_basis(false, BasisConfig());
  check(grc::test::remove_tree(dir), "remove the ASTC cache");
}

// The reduced variant of an oversized image: its own body size, cache entry and proof.
void test_astc_reduced_jobs() {
  using namespace grc::rs;
  const std::string dir = grc::test::temp_directory("grc-astc-reduced");
  std::string error;
  check(texture_cache().open({dir, 0}, &error), "open the ASTC cache");
  BasisConfig config;
  config.codec = GeneratedCodec::Astc;
  config.astc_opacity = true;
  config.min_px = 1;
  texture_delivery_set_basis(true, config);
  BasisConfig lookup = config;
  lookup.encode_workers = 0;
  constexpr auto kReduced = GeneratedKind::Reduced;

  PayloadPtr bytes;
  const auto copy = ramp_copy(5000, 6, 40, 255, &bytes);
  const auto full = run_astc(copy, bytes, config);
  const auto full_hash = full->outcome().hash;
  check(run_astc(copy, bytes, lookup, kReduced)->outcome().lookup_miss, "the full variant's entry is not the reduced one's");
  const auto cold = run_astc(copy, bytes, config, kReduced);
  const auto &made = cold->outcome();
  check(made.ok && made.cache == "miss" && !made.store_failed && made.hash != full_hash &&
            made.params == "astcenc-5.3.0/4x4/ldr-linear/fastest/max4096",
        "a reduced job encodes and stores");
  if (!made.ok || made.body == nullptr) return;
  const auto identity = identity_of(made.body, InflateSite::Basis);
  const auto data = block_data_bytes("ASTC_4x4", 4096, 5, true);
  std::vector<std::uint8_t> header;
  payload_header(payload_meta("ASTC_4x4", 4096, 5, true, data), static_cast<std::size_t>(data), &header);
  check(identity != nullptr && identity->size() == header.size() + static_cast<std::size_t>(data) &&
            std::equal(header.begin(), header.end(), identity->begin()) &&
            grc::sha256_hex(identity->data(), identity->size()) == made.hash,
        "the body is an ASTC_4x4 GRT1 of 4096x5 with that size's mip chain");
  const auto map = identity_of(made.opacity.body, InflateSite::Basis);
  const auto dimension = [](const PageBytes &m, std::size_t at) {
    return m[at] | m[at + 1] << 8 | m[at + 2] << 16 | m[at + 3] << 24;
  };
  check(map != nullptr && map->size() == 18 && (*map)[17] == 1 && dimension(*map, 8) == 5000 && dimension(*map, 12) == 6,
        "the proof has the texture's dimensions");
  const auto runs = texture_delivery_basis_stats();
  check(runs.encodes_run == 2 && runs.reduced.encodes_run == 1, "the reduced encode is counted as one");

  // A restart: no encode of either.
  texture_cache().close();
  check(texture_cache().open({dir, 0}, &error) && texture_cache().stats().entries == 4, "two bodies and two proofs persist");
  const auto warm = run_astc(copy, bytes, lookup, kReduced);
  check(warm->outcome().ok && warm->outcome().cache == "hit" && warm->outcome().hash == made.hash &&
            warm->outcome().opacity.hash == made.opacity.hash && run_astc(copy, bytes, lookup)->outcome().hash == full_hash &&
            texture_delivery_basis_stats().encodes_run == 2,
        "a warm restart serves both without an encode");

  // Two sizes can reduce to one body. Each keeps a proof of its own size.
  PayloadPtr flat_bytes[2];
  PayloadCopy flat[2];
  std::string bodies[2], proofs[2];
  for (int i = 0; i < 2; ++i) {
    const int w = 8192 << i, h = 4 << i;
    PageBytes pixels(static_cast<std::size_t>(w) * h * 4, 255);
    flat_bytes[i] = std::make_shared<const PayloadBytes>(encode_payload(5, w, h, false, pixels.data(), pixels.size()));
    flat[i].status = "ok";
    flat[i].format = 5;
    flat[i].width = w;
    flat[i].height = h;
    flat[i].hash = flat[i].source_key = grc::sha256_hex(flat_bytes[i]->data(), flat_bytes[i]->size());
    BasisJob job(1, 1, flat[i].hash, flat_bytes[i], "RGBA8", w, h, false, flat[i].source_key, kReduced);
    run_basis_job(&job, config);
    check(job.outcome().ok, "reduce a flat image");
    bodies[i] = job.outcome().hash;
    proofs[i] = job.outcome().opacity.hash;
  }
  check(bodies[0] == bodies[1] && !proofs[0].empty() && !proofs[1].empty() && proofs[0] != proofs[1],
        "one reduced body has a proof for each texture size");

  PayloadPtr small_bytes;
  const auto small = ramp_copy(10, 6, 40, 255, &small_bytes);
  check(!run_astc(small, small_bytes, config, kReduced)->outcome().ok, "an image within 4096 has no reduced variant");
  texture_cache().close();
  texture_delivery_set_basis(false, BasisConfig());
  check(grc::test::remove_tree(dir), "remove the ASTC cache");
}

// An eager stream (a file sink, the prepare step) makes both variants of an oversized image, and only
// the full one of any other.
void test_astc_reduced_eager() {
  using namespace grc::rs;
  BasisConfig config;
  config.codec = GeneratedCodec::Astc;
  config.min_px = 1;
  texture_delivery_set_basis(true, config);
  DeliveryPolicy policy;
  policy.mode = "astc";
  texture_delivery_set_policy(policy);
  Mirror mirror;
  mirror.set_root(kRootViewport, kRootCanvas, kRootXform);
  std::vector<BasisJobPtr> jobs;
  mirror.set_basis_submit([&](const BasisJobPtr &job) {
    jobs.push_back(job);
    return true;
  });
  PayloadPtr wide_bytes, small_bytes;
  const auto wide = ramp_copy(4100, 2, 9, 255, &wide_bytes);
  const auto small = ramp_copy(4096, 2, 9, 255, &small_bytes);
  mirror.texture_2d_create(400, wide, wide_bytes, 1);
  mirror.texture_2d_create(500, small, small_bytes, 1);
  drawing_item(&mirror, 600, 400, 1);
  drawing_item(&mirror, 601, 500, 1);
  mirror.service_basis(true, false);
  check(jobs.size() == 3, "three encodes for two images");
  if (jobs.size() != 3) return;
  for (std::size_t i = 0; i < 3; ++i) {
    check(mirror.basis_prepare_result(400) == BasisResult::Pending || i == 2, "prepare waits for both variants");
    run_basis_job(jobs[i].get(), config);
    mirror.service_basis(true, false);
  }
  check(mirror.basis_prepare_result(400) == BasisResult::Encoded && mirror.basis_prepare_result(500) == BasisResult::Encoded &&
            jobs.size() == 3,
        "and reports their outcome once");
  const auto frame = mirror.snapshot(1, 1);
  int two = 0, one = 0;
  for (const auto &entry : frame.state.textures) {
    if (entry.variants.size() == 2 && entry.width == 4100 && entry.variants[0].encoding == grc::rs2::VariantEncoding::Astc &&
        entry.variants[1].encoding == grc::rs2::VariantEncoding::Astc4096 &&
        frame.payloads.count(entry.variants[0].hash) == 1 && frame.payloads.count(entry.variants[1].hash) == 1) {
      ++two;
    }
    if (entry.variants.size() == 1 && entry.width == 4096) ++one;
    check(!entry.pending_astc && !entry.pending_astc4096, "an eager stream names nothing pending");
  }
  check(two == 1 && one == 1, "the oversized image lists both, the other one the full variant");
  texture_delivery_set_basis(false, BasisConfig());
  texture_delivery_set_policy(DeliveryPolicy());
}

// Another process stores the key while this job encodes: its body is published, and the proof
// describes that body and not the one this job made.
void test_astc_winner() {
  using namespace grc::rs;
  const std::string dir = grc::test::temp_directory("grc-astc-winner");
  std::string error;
  BasisConfig config;
  config.codec = GeneratedCodec::Astc;
  config.astc_opacity = true;
  PayloadPtr clear_bytes, opaque_bytes;
  const auto clear = ramp_copy(1024, 1024, 3, 0, &clear_bytes);
  const auto opaque = ramp_copy(1024, 1024, 90, 255, &opaque_bytes);
  texture_cache().close();
  const auto winner = run_astc(opaque, opaque_bytes, config);
  const auto body = identity_of(winner->outcome().body, InflateSite::Basis);
  check(winner->outcome().ok && body != nullptr, "encode the winner's body");
  if (body == nullptr) return;
  TextureCache peer;
  check(texture_cache().open({dir, 0}, &error) && peer.open({dir, 0}, &error), "open two writers");
  // The job's lookup is its first cache call; its encode then takes far longer than one small put.
  std::thread writer([&] {
    while (texture_cache().stats().misses == 0) std::this_thread::yield();
    check(peer.put({clear.source_key, "astc", winner->outcome().params}, winner->outcome().hash, body->data(),
                   body->size(), "grt.zst"),
          "the peer stores first");
  });
  const auto job = run_astc(clear, clear_bytes, config);
  writer.join();
  const auto &out = job->outcome();
  check(out.ok && out.cache == "miss" && !out.store_failed && out.hash == winner->outcome().hash &&
            out.body != nullptr && *out.body == *winner->outcome().body,
        "the first writer's bytes are published");
  const auto map = identity_of(out.opacity.body, InflateSite::Basis);
  check(map != nullptr && map->size() == 18 && (*map)[17] == 1, "the proof describes the adopted bytes");
  peer.close();
  texture_cache().close();
  check(grc::test::remove_tree(dir), "remove the two-writer cache");
}

void test_astc_mirror() {
  using namespace grc::rs;
  BasisConfig config;
  config.codec = GeneratedCodec::Astc;
  config.astc_opacity = true;
  config.min_px = 1;
  texture_delivery_set_basis(true, config);
  DeliveryPolicy policy;
  policy.mode = "astc";
  texture_delivery_set_policy(policy);
  Mirror mirror;
  mirror.set_root(kRootViewport, kRootCanvas, kRootXform);
  std::vector<BasisJobPtr> jobs;
  mirror.set_basis_submit([&](const BasisJobPtr &job) {
    jobs.push_back(job);
    return true;
  });
  PayloadPtr bytes, next_bytes;
  const auto copy = ramp_copy(16, 16, 9, 255, &bytes);
  const auto next = ramp_copy(16, 16, 77, 255, &next_bytes);
  mirror.texture_2d_create(400, copy, bytes, 1);
  drawing_item(&mirror, 600, 400, 1);
  mirror.service_basis(true, false);
  check(jobs.size() == 1, "an eligible image queues one encode");
  if (jobs.size() != 1) return;
  const auto version = mirror.snapshot(1, 1).state.textures[0].version;
  run_basis_job(jobs[0].get(), config);
  check(mirror.service_basis(true, false) == 1 && mirror.basis_prepare_result(400) == BasisResult::Encoded,
        "the finished encode attaches");
  const auto frame = mirror.snapshot(2, 2);
  const auto &entry = frame.state.textures[0];
  const auto &out = jobs[0]->outcome();
  check(entry.version == version && entry.hash == copy.hash && entry.variants.size() == 1 &&
            entry.variants[0].encoding == grc::rs2::VariantEncoding::Astc &&
            entry.variants[0].hash == out.hash && entry.variants[0].payload_bytes == out.body->identity_size() &&
            entry.variants[0].opacity_hash == out.opacity.hash && frame.payloads.count(out.hash) == 1 &&
            frame.payloads.count(out.opacity.hash) == 1,
        "the variant appears at the same version, with its body and proof");
  mirror.texture_2d_update(400, next, next_bytes, 0, 3);
  mirror.service_basis(true, false);
  const auto updated = mirror.snapshot(3, 3);
  check(jobs.size() == 1 && updated.state.textures[0].variants.empty() && updated.payloads.count(out.hash) == 0,
        "an update drops the variant and the image stays ineligible");
  texture_delivery_set_basis(false, BasisConfig());
  texture_delivery_set_policy(DeliveryPolicy());
}

// A generated form above the payload limit is left off its entry, neither it nor its opacity map is
// among the snapshot's bodies, and its pending name goes once the encode has settled.
void test_astc_over_limit() {
  using namespace grc::rs;
  BasisConfig config;
  config.codec = GeneratedCodec::Astc;
  config.astc_opacity = true;
  config.min_px = 1;
  texture_delivery_set_basis(true, config);
  DeliveryPolicy policy;
  policy.mode = "astc";
  texture_delivery_set_policy(policy);
  Mirror mirror;
  mirror.set_root(kRootViewport, kRootCanvas, kRootXform);
  BasisJobPtr queued;
  // Forms are named pending by a live-only stream, and only while a viewer wants them.
  mirror.set_basis_submit([&queued](const BasisJobPtr &job) { queued = job; return true; }, true);
  mirror.update_live_basis_demand(BasisDemand::from_hello("astc,decoded", "astc", "gsw-canvas", "astc"));
  PayloadPtr bytes;
  const auto copy = ramp_copy(16, 16, 9, 255, &bytes);
  mirror.texture_2d_create(400, copy, bytes, 1);
  drawing_item(&mirror, 600, 400, 1);
  mirror.service_basis(true, false);
  check(queued && mirror.snapshot(1, 1).state.textures[0].pending_astc,
        "the form is named pending while its encode runs");
  if (queued) {
    run_basis_job(queued.get(), config);
    const auto &out = queued->outcome();
    check(out.ok && out.body != nullptr && !out.opacity.hash.empty(), "the encode makes a form");
    if (out.body != nullptr) {
      texture_delivery_set_payload_limit(out.body->identity_size() - 1);
      check(mirror.service_basis(true, false) == 1 &&
                mirror.basis_prepare_result(400) == BasisResult::Encoded,
            "the finished encode settles although its form is above the limit");
      const auto frame = mirror.snapshot(2, 2);
      const auto &entry = frame.state.textures[0];
      check(entry.hash == copy.hash && entry.variants.empty() && !entry.pending_astc &&
                !entry.pending_astc4096,
            "the entry keeps its decoded body, offers no form and names none pending");
      check(frame.payloads.count(copy.hash) == 1 && frame.payloads.count(out.hash) == 0 &&
                frame.payloads.count(out.opacity.hash) == 0,
            "no body of the left-out form is served");
    }
  }
  texture_delivery_set_payload_limit(0);
  texture_delivery_set_basis(false, BasisConfig());
  texture_delivery_set_policy(DeliveryPolicy());
}

void test_basis_prepare_result() {
  using namespace grc::rs;
  BasisConfig config;
  config.min_px = 64;
  texture_delivery_set_basis(true, config);
  Mirror mirror;
  BasisJobPtr queued;
  mirror.set_basis_submit([&queued](const BasisJobPtr &job) { queued = job; return true; });
  PayloadPtr image, small;
  const auto image_copy = sync_copy(8, 8, 19, &image);
  const auto small_copy = sync_copy(4, 4, 22, &small);
  mirror.texture_2d_create(400, image_copy, image, 1);
  mirror.texture_2d_create(500, small_copy, small, 1);
  mirror.service_basis(true, false);
  check(queued && mirror.basis_prepare_result(400) == BasisResult::Pending,
        "prepare waits while the encode is unfinished");
  check(mirror.basis_prepare_result(500) == BasisResult::Small &&
            mirror.basis_prepare_result(600) == BasisResult::Unavailable,
        "prepare reports a declined image and an unknown RID without encoding");
  if (queued) {
    run_basis_job(queued.get(), config);
    check(mirror.service_basis(true, false) == 1 &&
              mirror.basis_prepare_result(400) == BasisResult::Encoded,
          "prepare reports the attached encode after completion");
  }
  texture_delivery_set_basis(false, BasisConfig());
}

void test_live_basis_copy_settlement() {
  using namespace grc::rs;
  BasisConfig config;
  config.min_px = 1;
  texture_delivery_set_basis(true, config);
  DeliveryPolicy policy;
  policy.mode = "basis-uastc";
  texture_delivery_set_policy(policy);
  Mirror mirror;
  mirror.set_root(kRootViewport, kRootCanvas, kRootXform);
  mirror.set_publish_pending(true);
  std::vector<BasisJobPtr> jobs;
  mirror.set_basis_submit([&](const BasisJobPtr &job) {
    jobs.push_back(job);
    return true;
  }, true);
  const auto bc = BasisDemand::from_hello("block,uastc,decoded", "s3tc", "gsw-canvas");
  PayloadPtr bytes;
  auto copy = sync_copy(8, 8, 63, &bytes);
  const auto prediction = predicted(copy);
  auto async = std::make_shared<TextureJob>(prediction);
  const PageBytes blocks(32, 0x53);
  copy.block_bytes = std::make_shared<PayloadBytes>(
      encode_payload(17, 8, 8, false, blocks.data(), blocks.size()));
  copy.block_hash = grc::sha256_hex(copy.block_bytes->data(), copy.block_bytes->size());
  copy.block_format = "DXT1";
  copy.block_payload_bytes = static_cast<std::int64_t>(copy.block_bytes->size());
  mirror.update_live_basis_demand(bc);
  mirror.texture_2d_create(200, prediction, nullptr, 1, async);
  drawing_item(&mirror, 600, 200, 1);
  mirror.service_basis(true, false);
  check(jobs.empty(), "an unfinished decoded copy cannot start Basis work");
  mirror.snapshot(1, 1);
  async->finish(copy, bytes);
  mirror.service_basis(true, false);
  const auto settled = mirror.snapshot(2, 2);
  check(jobs.empty() && settled.payloads.count(copy.hash) == 1 &&
            settled.payloads.count(copy.block_hash) == 1,
        "a settled copy publishes its actual native block and suppresses the encode");
  const auto astc = BasisDemand::from_hello("block,uastc,decoded", "astc", "gsw-canvas");
  mirror.update_live_basis_demand(astc);
  mirror.service_basis(true, false);
  check(jobs.size() == 1 && jobs[0]->source_hash() == copy.hash,
        "changed demand admits the settled image when its block is unusable");
  texture_delivery_set_basis(false, BasisConfig());
  texture_delivery_set_policy(DeliveryPolicy());
}

void test_live_basis_obsolete_work() {
  using namespace grc::rs;
  BasisConfig config;
  config.min_px = 1;
  config.encode_workers = 1;
  texture_delivery_set_basis(true, config);
  Mirror mirror;
  std::vector<BasisJobPtr> jobs;
  mirror.set_basis_submit([&](const BasisJobPtr &job) {
    jobs.push_back(job);
    return true;
  }, true);
  const auto demand = BasisDemand::from_hello("uastc,decoded", "bptc", "gsw-canvas");
  mirror.update_live_basis_demand(demand);
  PayloadPtr bytes;
  const auto copy = sync_copy(8, 8, 72, &bytes);
  PayloadPtr replacement_bytes;
  const auto replacement = sync_copy(8, 8, 73, &replacement_bytes);
  for (const auto rid : {100, 200, 300}) mirror.texture_2d_create(rid, copy, bytes, 1);
  mirror.texture_2d_create(400, replacement, replacement_bytes, 1);
  mirror.service_basis(true, false);
  check(jobs.size() == 2, "live work saturates with two waiting or running jobs");
  if (jobs.size() != 2) return;
  check(jobs[0]->try_start(), "claim the job before updating its texture");
  const auto updated = texture_delivery_basis_stats().declined_updated;
  mirror.texture_2d_update(100, replacement, replacement_bytes, 0, 2);
  mirror.free_rid(300, 2);
  mirror.texture_replace(200, 400, 2);
  mirror.service_basis(true, false);
  check(jobs[1]->done() && jobs[1]->outcome().error == "abandoned" &&
            jobs.size() == 3 && jobs[2]->id() == 2 && jobs[2]->source_hash() == replacement.hash,
        "free removes a deferred ID and replacement cancels the obsolete job before requeueing");
  if (jobs.size() != 3) return;
  const auto stale = texture_delivery_basis_stats().stale;
  jobs[0]->finish({});
  mirror.service_basis(true, false);
  check(texture_delivery_basis_stats().stale == stale + 1 && jobs.size() == 3,
        "the in-flight job from before the update is discarded and the updated image stays ineligible");
  check(mirror.basis_prepare_result(100) == BasisResult::Updated &&
            texture_delivery_basis_stats().declined_updated == updated + 1,
        "a synchronous update under steady demand records one permanent decline");

  check(jobs[2]->try_start(), "claim the replacement job before reset");
  mirror.reset();
  mirror.update_live_basis_demand(demand);
  mirror.texture_2d_create(100, copy, bytes, 3);
  mirror.texture_2d_create(200, replacement, replacement_bytes, 3);
  mirror.service_basis(true, false);
  check(jobs.size() == 4 && jobs[3]->id() == 1,
        "reset reuses IDs but the old in-flight job still counts against the bound");
  jobs[2]->finish({});
  mirror.service_basis(true, false);
  check(jobs.size() == 5 && jobs[4]->id() == 2 && jobs[4] != jobs[2] &&
            texture_delivery_basis_stats().stale == stale + 2,
        "a completion from before reset cannot attach to a reused ID");
  texture_delivery_set_basis(false, BasisConfig());
}

void test_preview_current() {
  Mirror mirror;
  PayloadPtr bytes;
  const auto copy = sync_copy(8,8,37,&bytes);
  auto job = std::make_shared<TextureJob>(predicted(copy));
  mirror.texture_2d_create(1234,predicted(copy),nullptr,1,job);
  check(!mirror.preview_current(0,1234,1,copy.hash), "preview rejects unfinished hint source");
  job->finish(copy,bytes);
  const auto epoch = mirror.epoch();
  std::uint64_t version = 0;
  check(mirror.preview_current(0,1234,0,copy.hash,&version) && version == 1, "hint preview binds current version read-only");
  check(mirror.preview_current(0,1234,1,copy.hash), "preview accepts finished hint source without settling");
  check(mirror.epoch() == epoch, "preview validation leaves mirror epoch unchanged");
  check(!mirror.preview_current(0,1234,2,copy.hash), "preview rejects changed version");
  check(!mirror.preview_current(0,1234,1,std::string(64,'f')), "preview rejects changed hash");
  const auto newer = sync_copy(8,8,99,&bytes);
  auto pending = std::make_shared<TextureJob>(predicted(newer));
  mirror.texture_2d_update(1234,predicted(newer),nullptr,0,2,pending);
  check(!mirror.preview_current(0,1234,1,copy.hash), "new pending content invalidates published preview");
}

// --- configuration -------------------------------------------------------------------------

void test_parse() {
  TextureWorkerConfig c;
  std::string error;
  check(grc::rs::parse_texture_workers(nullptr, nullptr, nullptr, nullptr, &c, &error) &&
            !c.async() && c.min_bytes == 0 && c.delay_ms == 0 &&
            grc::rs::texture_workers_name(c) == "sync",
        "unset: sync, no threshold (TDR: every copy on a worker)");
  check(grc::rs::parse_texture_workers("sync", nullptr, nullptr, nullptr, &c, &error) && !c.async(),
        "sync");
  check(grc::rs::parse_texture_workers("2", "0", "30", nullptr, &c, &error) && c.workers == 2 &&
            c.min_bytes == 0 && c.delay_ms == 30 && grc::rs::texture_workers_name(c) == "2",
        "2 workers, every copy, 30 ms delay");
  check(grc::rs::parse_texture_workers("16", nullptr, nullptr, "publish-before-ready", &c, &error) &&
            c.fault_publish_before_ready,
        "the fault knob with workers");
  check(!grc::rs::parse_texture_workers("0", nullptr, nullptr, nullptr, &c, &error), "0 refused");
  check(grc::rs::parse_texture_workers("2", nullptr, nullptr, nullptr, &c, &error, "publish") &&
            c.publish_pending &&
            grc::rs::parse_texture_workers("2", nullptr, nullptr, nullptr, &c, &error, "hold") &&
            !c.publish_pending &&
            !grc::rs::parse_texture_workers("sync", nullptr, nullptr, nullptr, &c, &error, "publish") &&
            !grc::rs::parse_texture_workers("2", nullptr, nullptr, nullptr, &c, &error, "now") &&
            error.find("invalid GRC_TEXTURE_PENDING=now") == 0,
        "GRC_TEXTURE_PENDING: publish needs workers, hold is the default, anything else is refused");
  check(!grc::rs::parse_texture_workers("17", nullptr, nullptr, nullptr, &c, &error), "17 refused");
  check(!grc::rs::parse_texture_workers("two", nullptr, nullptr, nullptr, &c, &error), "text refused");
  check(!grc::rs::parse_texture_workers("2", "-1", nullptr, nullptr, &c, &error), "negative refused");
  check(!grc::rs::parse_texture_workers("sync", nullptr, "5", nullptr, &c, &error),
        "a delay without workers is refused");
  check(!grc::rs::parse_texture_workers("sync", nullptr, nullptr, "publish-before-ready", &c,
                                        &error),
        "the fault without workers is refused");
  check(!grc::rs::parse_texture_workers("2", nullptr, nullptr, "other", &c, &error) &&
            error.find("GRC_TEXTURE_WORKER_FAULT") != std::string::npos,
        "an unknown fault is refused, named");
}

// --- the pool ------------------------------------------------------------------------------

void test_pool() {
  TextureWorkerPool pool;
  check(!pool.running() && !pool.submit([] {}), "a pool that never started refuses work");
  check(pool.start(3, 0) && pool.running() && !pool.start(2, 0), "start once");
  std::atomic<int> ran{0};
  std::atomic<int> peak{0};
  std::atomic<int> now{0};
  for (int i = 0; i < 40; ++i) {
    check(pool.submit([&] {
      const int in = ++now;
      int p = peak.load();
      while (in > p && !peak.compare_exchange_weak(p, in)) {
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
      --now;
      ++ran;
    }),
          "submit while running");
  }
  pool.drain();
  check(ran.load() == 40, "drain waits for every queued job");
  check(peak.load() >= 2 && peak.load() <= 3, "jobs run in parallel, at most `workers` at a time");
  const TextureWorkerPool::Stats st = pool.stats();
  check(st.submitted == 40 && st.completed == 40 && st.max_queued >= 1, "stats count every job");
  // stop() drains first: work queued before it always runs; work after it is refused.
  for (int i = 0; i < 10; ++i) {
    pool.submit([&] {
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
      ++ran;
    });
  }
  pool.stop();
  check(ran.load() == 50 && !pool.running(), "stop drains the queue, then joins");
  check(!pool.submit([] {}), "a stopped pool refuses work (the caller copies inline)");
  pool.stop();  // idempotent
  // restartable, and the delay knob holds a job back
  check(pool.start(1, 40), "restart with a delay");
  auto job = std::make_shared<TextureJob>(PayloadCopy());
  const auto t0 = std::chrono::steady_clock::now();
  pool.submit([job] { job->finish(PayloadCopy(), nullptr); });
  job->wait();
  const auto waited = std::chrono::steady_clock::now() - t0;
  check(waited >= std::chrono::milliseconds(35), "GRC_TEXTURE_WORKER_DELAY_MS delays the result");
  pool.stop();
}

void test_pool_bounded_admission() {
  TextureWorkerPool pool;
  check(pool.start(1, 0), "start a worker for bounded admission");
  std::promise<void> release;
  auto gate = release.get_future();
  check(pool.submit([&gate] { gate.wait(); }, false, 2), "first job fits the live bound");
  check(pool.submit([] {}, false, 2), "second job fits the live bound");
  check(!pool.submit([] {}, false, 2), "the worker pool refuses a third job without waiting");
  release.set_value();
  pool.drain();
  const auto stats = pool.stats();
  check(stats.submitted == 2 && stats.completed == 2, "drain finishes both admitted jobs");
  pool.stop();
}

// A gate keeps the worker occupied until all three queued positions are known.
void test_submit_front() {
  TextureWorkerPool pool;
  check(!pool.submit_front([] {}), "front submit refuses a pool that never started");
  check(pool.start(1, 0), "front submit starts one worker");
  std::mutex mutex;
  std::condition_variable cv;
  bool entered = false, release = false;
  std::vector<char> order;
  check(pool.submit([&] {
    std::unique_lock<std::mutex> lock(mutex);
    entered = true;
    cv.notify_all();
    cv.wait(lock, [&] { return release; });
  }), "gate submitted");
  {
    std::unique_lock<std::mutex> lock(mutex);
    cv.wait(lock, [&] { return entered; });
  }
  check(pool.submit([&] { order.push_back('A'); }), "A submitted");
  check(pool.submit([&] { order.push_back('B'); }), "B submitted");
  check(pool.submit_front([&] { order.push_back('C'); }), "C submitted at front");
  {
    std::lock_guard<std::mutex> lock(mutex);
    release = true;
  }
  cv.notify_all();
  pool.stop();
  check(order == std::vector<char>({'C', 'A', 'B'}), "front submit runs C, A, B");
  const auto stats = pool.stats();
  check(stats.submitted == 4 && stats.completed == 4 && stats.max_queued == 3,
        "front submit uses the same stats");
  check(!pool.submit_front([] {}), "front submit refuses a stopped pool");
}

// Entries that own their delay must bypass the pool delay, at either queue end.
void test_entry_delay() {
  TextureWorkerPool pool;
  check(pool.start(1, 300), "per-entry delay starts one worker");
  check(pool.delay_ms() == 300, "configured delay is available to warm tasks");
  for (bool front : {false, true}) {
    const auto t0 = std::chrono::steady_clock::now();
    std::chrono::steady_clock::duration elapsed{};
    auto work = [&] { elapsed = std::chrono::steady_clock::now() - t0; };
    check(front ? pool.submit_front(work, false) : pool.submit(work, false),
          "entry with its own delay is accepted");
    pool.drain();
    check(elapsed < std::chrono::milliseconds(200), "pool_delay=false bypasses pool sleep");
  }
  const auto t0 = std::chrono::steady_clock::now();
  std::chrono::steady_clock::duration elapsed{};
  check(pool.submit([&] { elapsed = std::chrono::steady_clock::now() - t0; }),
        "default entry is accepted");
  pool.drain();
  check(elapsed >= std::chrono::milliseconds(290), "default entry retains pool sleep");
  pool.stop();
  check(pool.stats().submitted == 3 && pool.stats().completed == 3,
        "per-entry delay preserves submitted and completed accounting");
}

// A stop racing submits from other threads never loses a job: each is either run by the pool or
// refused (and then run by its caller).
void test_stop_race() {
  TextureWorkerPool pool;
  pool.start(2, 0);
  std::atomic<int> done{0};
  std::vector<std::thread> hooks;
  for (int t = 0; t < 4; ++t) {
    hooks.emplace_back([&] {
      for (int i = 0; i < 200; ++i) {
        if (!pool.submit([&] { ++done; })) {
          ++done;  // inline, as hooks.cpp falls back
        }
      }
    });
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(1));
  pool.stop();
  for (std::thread &h : hooks) {
    h.join();
  }
  check(done.load() == 800, "every copy runs exactly once across a stop");
}

// --- the job --------------------------------------------------------------------------------

void test_job() {
  PayloadPtr bytes;
  const PayloadCopy sync = sync_copy(4, 4, 7, &bytes);
  TextureJob job(predicted(sync));
  check(!job.done(), "a new job is pending");
  job.finish(sync, bytes);
  check(job.done() && !job.mispredict() && job.bytes() == bytes, "finished as predicted");
  PayloadCopy filled = predicted(sync);
  job.fill(&filled);
  check(filled.hash == sync.hash && filled.copy_ns == 11 && filled.hash_ns == 22 && filled.worker,
        "fill takes the content and keeps the hook's own columns");

  TextureJob bad(predicted(sync));
  PayloadCopy refused = sync;
  refused.status = "unsupported";
  refused.reason = "unsupported-format";
  refused.hash.clear();
  bad.finish(refused, nullptr);
  check(bad.mispredict(), "a worker refusal the hook did not predict is a mispredict");
  TextureJob empty(predicted(sync));
  empty.finish(sync, nullptr);
  check(empty.mispredict(), "an ok copy without bytes is a mispredict");
}

// --- mirror + hold-back ------------------------------------------------------------------------

// One scripted session, applied to a mirror either synchronously or with predictions plus jobs.
struct Session {
  Mirror mirror;
  std::vector<TextureJobPtr> jobs;          // async only, in submission order
  std::vector<PayloadCopy> results;         // what each job's worker will deliver
  std::vector<PayloadPtr> result_bytes;
  bool async = false;

  void create(std::uint64_t rid, std::uint8_t value, std::uint64_t frame) {
    PayloadPtr bytes;
    const PayloadCopy sync = sync_copy(8, 8, value, &bytes);
    if (!async) {
      mirror.texture_2d_create(rid, sync, bytes, frame);
      return;
    }
    auto job = std::make_shared<TextureJob>(predicted(sync));
    mirror.texture_2d_create(rid, predicted(sync), nullptr, frame, job);
    jobs.push_back(job);
    results.push_back(sync);
    result_bytes.push_back(bytes);
  }
  void update(std::uint64_t rid, std::uint8_t value, std::uint64_t frame) {
    PayloadPtr bytes;
    const PayloadCopy sync = sync_copy(8, 8, value, &bytes);
    if (!async) {
      mirror.texture_2d_update(rid, sync, bytes, 0, frame);
      return;
    }
    auto job = std::make_shared<TextureJob>(predicted(sync));
    mirror.texture_2d_update(rid, predicted(sync), nullptr, 0, frame, job);
    jobs.push_back(job);
    results.push_back(sync);
    result_bytes.push_back(bytes);
  }
  void finish(std::size_t i) { jobs[i]->finish(results[i], result_bytes[i]); }
};

// frames 1..6: two textures drawn at 1, a third at 3, an update of the first at 4, a replace at 5.
void script(Session *s, std::uint64_t frame) {
  Mirror &m = s->mirror;
  switch (frame) {
    case 1:
      s->create(500, 10, 1);
      s->create(501, 20, 1);
      drawing_item(&m, 100, 500, 1);
      drawing_item(&m, 101, 501, 1);
      break;
    case 3:
      s->create(502, 30, 3);
      drawing_item(&m, 102, 502, 3);
      break;
    case 4:
      s->update(500, 40, 4);
      break;
    case 5:
      m.texture_replace(501, 502, 5);
      break;
    default:
      break;
  }
}

void test_holdback_equals_sync() {
  Session sync;
  sync.mirror.set_root(kRootViewport, kRootCanvas, kRootXform);
  Session async;
  async.async = true;
  async.mirror.set_root(kRootViewport, kRootCanvas, kRootXform);
  HoldBack hold;
  std::vector<std::vector<std::uint8_t>> sync_tx(7);
  std::vector<bool> published(7, false);
  // Jobs finish late: the frame-1 pair at frame 2's callback (one of them at frame 3's), the
  // frame-3 create at frame 6's, the update at frame 4's own.
  for (std::uint64_t frame = 1; frame <= 6; ++frame) {
    script(&sync, frame);
    script(&async, frame);
    if (frame == 2) async.finish(0);
    if (frame == 3) async.finish(1);
    if (frame == 4) async.finish(3);
    if (frame == 6) async.finish(2);
    Captured cs = sync.mirror.snapshot(frame, frame);
    sync_tx[frame] = full_bytes(cs);
    HeldSnapshot offered;
    offered.snapshot = async.mirror.snapshot(frame, frame);
    offered.frame = frame;
    HeldSnapshot ready;
    bool publish = false;
    std::string error;
    check(hold.offer(std::move(offered), frame, false, &ready, &publish, &error) && error.empty(),
          "offer");
    if (publish) {
      check(ready.snapshot.pending.empty(), "a published snapshot has nothing pending");
      // seq is the mirror's argument here, equal to the frame, so the bytes compare directly.
      check(full_bytes(ready.snapshot) == sync_tx[ready.frame],
            "a published async snapshot equals the synchronous snapshot of the same frame");
      if (ready.frame == frame) {
        bool same = ready.snapshot.payloads.size() == cs.payloads.size();
        for (const auto &e : cs.payloads) {
          const auto it = ready.snapshot.payloads.find(e.first);
          same = same && it != ready.snapshot.payloads.end() && *it->second == *e.second;
        }
        check(same, "same payload map as the synchronous snapshot");
      }
      published[ready.frame] = true;
    }
  }
  // Callback 3 publishes frame 2 (both frame-1 jobs done by then) while frame 3's own create is
  // pending; frames 3-5 wait for job 2, which frame 6's callback publishes with them coalesced.
  check(!published[1] && published[2] && !published[3] && !published[4] && !published[5] &&
            published[6],
        "every snapshot naming a pending texture is held; the newest ready one is published");
  check(hold.stats().held_callbacks == 4 && hold.stats().coalesced == 4 &&
            hold.stats().published_late == 1 && hold.stats().max_lag_frames == 1 &&
            hold.held() == 0,
        "held callbacks are counted and coalesced into the publish");
}

void test_holdback_newest_ready_wins() {
  Session async;
  async.async = true;
  async.mirror.set_root(kRootViewport, kRootCanvas, kRootXform);
  HoldBack hold;
  HeldSnapshot ready;
  bool publish = false;
  std::string error;
  // frame 1: create (job 0); frame 2: update replaces it (job 1) and finishes first.
  async.create(500, 1, 1);
  drawing_item(&async.mirror, 100, 500, 1);
  HeldSnapshot a;
  a.snapshot = async.mirror.snapshot(1, 1);
  a.frame = 1;
  hold.offer(std::move(a), 1, false, &ready, &publish, &error);
  check(!publish, "frame 1 held");
  async.update(500, 2, 2);
  async.finish(1);
  HeldSnapshot b;
  b.snapshot = async.mirror.snapshot(2, 2);
  b.frame = 2;
  hold.offer(std::move(b), 2, false, &ready, &publish, &error);
  check(publish && ready.frame == 2 && hold.held() == 0,
        "the newest ready snapshot is published although an older one is still pending");
  async.finish(0);  // the superseded job finishing late changes nothing
  HeldSnapshot c;
  c.snapshot = async.mirror.snapshot(3, 3);
  c.frame = 3;
  hold.offer(std::move(c), 3, false, &ready, &publish, &error);
  check(publish && ready.snapshot.pending.empty() && ready.snapshot.state.textures.size() == 1 &&
            ready.snapshot.state.textures[0].hash == async.results[1].hash,
        "a superseded job never reaches the entry");
}

void test_holdback_finish_and_fault() {
  Session async;
  async.async = true;
  async.mirror.set_root(kRootViewport, kRootCanvas, kRootXform);
  async.create(500, 1, 1);
  drawing_item(&async.mirror, 100, 500, 1);
  {
    HoldBack hold;
    HeldSnapshot s;
    s.snapshot = async.mirror.snapshot(1, 1);
    s.frame = 1;
    HeldSnapshot ready;
    bool publish = false;
    std::string error;
    hold.offer(std::move(s), 1, false, &ready, &publish, &error);
    check(!publish && hold.held() == 1, "held at the end of the stream");
    std::thread worker([&] {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
      async.finish(0);
    });
    HeldSnapshot last;
    check(hold.take_newest(&last, &error) && last.frame == 1 && last.snapshot.pending.empty() &&
              last.snapshot.state.textures[0].hash == async.results[0].hash,
          "take_newest waits for the jobs and resolves the last held snapshot");
    worker.join();
    check(!hold.take_newest(&last, &error) && error.empty(), "nothing held afterwards");
  }
  // publish-before-ready: published at once, all-zero hash, no payload
  Session faulty;
  faulty.async = true;
  faulty.mirror.set_root(kRootViewport, kRootCanvas, kRootXform);
  faulty.create(500, 1, 1);
  HoldBack hold;
  HeldSnapshot s;
  s.snapshot = faulty.mirror.snapshot(1, 1);
  s.frame = 1;
  HeldSnapshot ready;
  bool publish = false;
  std::string error;
  check(hold.offer(std::move(s), 1, true, &ready, &publish, &error) && publish &&
            ready.snapshot.state.textures[0].hash == std::string(64, '0') &&
            ready.snapshot.payloads.empty(),
        "the fault publishes a pending texture with a zero hash and no payload");
  faulty.finish(0);
}

void test_mispredict() {
  Session async;
  async.async = true;
  async.mirror.set_root(kRootViewport, kRootCanvas, kRootXform);
  async.create(500, 1, 1);
  PayloadCopy refused = async.results[0];
  refused.status = "unsupported";
  refused.reason = "unsupported-format";
  async.jobs[0]->finish(refused, nullptr);
  HoldBack hold;
  HeldSnapshot s;
  s.snapshot = async.mirror.snapshot(1, 1);
  s.frame = 1;
  HeldSnapshot ready;
  bool publish = false;
  std::string error;
  check(!hold.offer(std::move(s), 1, false, &ready, &publish, &error) && !publish &&
            error.rfind("texture-worker-mispredict", 0) == 0,
        "a mispredict is the typed stream error, never a publish");
}

void test_mirror_stats_and_free() {
  Session async;
  async.async = true;
  async.mirror.set_root(kRootViewport, kRootCanvas, kRootXform);
  async.create(500, 1, 1);
  check(async.mirror.stats().texture_payload_bytes == 0, "a pending payload is not counted");
  async.finish(0);
  check(async.mirror.stats().texture_payload_bytes == async.result_bytes[0]->size(),
        "a finished job's payload is counted before it settles");
  // a texture freed while pending: no hold, a tombstone without a hash
  async.create(501, 2, 2);
  async.mirror.free_rid(501, 2);
  const Captured c = async.mirror.snapshot(2, 2);
  check(c.pending.empty(), "a freed pending texture holds nothing back");
  async.finish(1);
}

// The mirror can forget a texture and its worker before a late viewer asks
// for the frame. A retained drawing owns the exact job and its eventual bytes.
void test_once_freed_pending(bool publish_pending) {
  using namespace grc::rs;
  using namespace grc::rs2;
  Mirror mirror;
  mirror.set_root(kRootViewport, kRootCanvas, kRootXform);
  mirror.set_viewports(true);
  mirror.set_publish_pending(publish_pending);
  constexpr std::uint64_t vp = 0x3000;
  mirror.viewport_create(vp, 1);
  mirror.viewport_set_size(vp, 64, 64, 1);
  mirror.viewport_set_active(vp, true, 1);
  mirror.viewport_attach_canvas(vp, kRootCanvas, 1);
  mirror.viewport_set_update_mode(vp, 1, 1);

  PayloadPtr body;
  const auto actual = sync_copy(8, 8, 77, &body);
  auto job = std::make_shared<TextureJob>(predicted(actual));
  mirror.texture_2d_create(500, predicted(actual), nullptr, 1, job);
  drawing_item(&mirror, 600, 500, 1);
  OnceHold hold;
  std::string error;
  auto callback = [&](std::uint64_t frame) {
    const bool drawing = hold.prepare(mirror.once_viewports());
    check(drawing == (frame == 1), "once drawing due only on first callback");
    mirror.once_inputs(hold.particles(), hold.reads_time());
    auto c = mirror.snapshot(frame, frame, true);
    hold.project(c, [&](OnceTable table) { return mirror.allocate_once_id(table); },
        [&](Captured &retained) {
          bool changed = false;
          check(resolve_once_captured(retained, changed, &error), "once worker settles");
        });
    return c;
  };
  const auto drawing = callback(1);
  check(full_bytes(drawing) == full_bytes(mirror.snapshot(1, 1, true)), "before engagement bytes match");
  mirror.free_rid(600, 2);
  mirror.free_rid(500, 2);
  auto pending = callback(2);
  check(hold.engaged(), "once held after freeing drawing inputs");
  if (publish_pending) {
    check(pending.pending.empty() && !pending.once_pending.empty(), "publish-pending job retained");
  } else {
    check(pending.pending.size() == 1, "hold-pending job retained");
    if (pending.pending.size() == 1) {
      check(pending.state.textures[pending.pending[0].index].kind == TextureKind::Image,
            "pending position names the copied image");
    }
  }
  job->finish(actual, body);
  auto completed = callback(3);
  check(completed.pending.empty() && completed.once_pending.empty(), "retained worker no longer pending");
  check(completed.payloads.count(actual.hash) && completed.serving_payloads().count(actual.hash),
        "held image body is named and served after live free");
  bool image = false;
  for (const auto &t : completed.state.textures) {
    if (t.hash == actual.hash && t.status == TextureStatus::Ok) image = true;
  }
  check(image, "held image entry uses its completed hash");
  hold.give_up();
  auto dropped = callback(4);
  check(!dropped.payloads.count(actual.hash) && !hold.engaged() &&
            hold.counters().given_up == 1, "giving up the hold releases the retained image");
  hold.clear();
  mirror.reset();
  check(!mirror.once_viewports_tracked() && hold.retained().empty(), "another arm starts clean");
}

void test_once_pending_material(bool default_texture, bool direct_unsupported) {
  using namespace grc::rs;
  using namespace grc::rs2;
  Mirror mirror;
  mirror.set_root(kRootViewport, kRootCanvas, kRootXform);
  mirror.set_viewports(true);
  mirror.set_publish_pending(true);
  constexpr std::uint64_t vp = 0x3000;
  mirror.viewport_create(vp, 1);
  mirror.viewport_set_size(vp, 64, 64, 1);
  mirror.viewport_set_active(vp, true, 1);
  mirror.viewport_attach_canvas(vp, kRootCanvas, 1);
  mirror.viewport_set_update_mode(vp, 1, 1);
  PayloadPtr body;
  const auto actual = sync_copy(8, 8, 77, &body);
  auto job = std::make_shared<TextureJob>(predicted(actual));
  mirror.texture_2d_create(500, predicted(actual), nullptr, 1, job);
  drawing_item(&mirror, 600, 500, 1);
  OnceHold hold;
  hold.prepare(mirror.once_viewports());
  auto drawing = mirror.snapshot(1, 1, true);
  check(drawing.once_pending.size() == 1, "material drawing has pending image");
  const auto image = drawing.once_pending.front().ready.id;
  TextureEntry unsupported;
  unsupported.id = 900;
  unsupported.status = TextureStatus::Unsupported;
  unsupported.has_reason = true;
  drawing.state.textures.set(unsupported);
  TextureEntry proxy;
  proxy.id = 901;
  proxy.kind = TextureKind::Proxy;
  proxy.has_target = true;
  proxy.target = unsupported.id;
  drawing.state.textures.set(proxy);
  MaterialEntry material;
  material.id = 1;
  ShaderEntry shader;
  shader.id = 1;
  if (default_texture) {
    shader.default_textures = {{"a", 0, image}, {"b", 0, direct_unsupported ? unsupported.id : proxy.id}};
    drawing.state.shaders.set(shader);
    material.has_shader = true;
    material.shader = shader.id;
  } else {
    for (const auto &[name, id] : std::array<std::pair<const char *, std::uint32_t>, 2>{{
             {"a", image}, {"b", direct_unsupported ? unsupported.id : proxy.id}}}) {
      Param param;
      param.name = name;
      param.type = VariantType::Rid;
      param.has_tex = true;
      param.tex = id;
      material.params.push_back(param);
    }
  }
  drawing.state.materials.set(material);
  auto &item = drawing.state.items.mut(0);
  item.has_material = true;
  item.material = material.id;
  drawing.state.unsupported.push_back({"canvas_item_set_material", true, item.id,
                                       UnsupportedReason::UnsupportedMaterial});
  const auto allocate = [&](OnceTable table) {
    // The test's extra resources are disjoint from the mirror's live IDs.
    return mirror.allocate_once_id(table) + 1000;
  };
  std::string error;
  const auto resolve = [&](Captured &c) {
    bool changed = false;
    check(resolve_once_captured(c, changed, &error), "material worker settles");
  };
  hold.project(drawing, allocate, resolve);
  mirror.free_rid(600, 2);
  mirror.free_rid(500, 2);
  hold.prepare(mirror.once_viewports());
  auto live = mirror.snapshot(2, 2, true);
  hold.project(live, allocate, resolve);
  check(hold.engaged(), "pending material retained after freeing inputs");
  job->finish(actual, body);
  hold.prepare(mirror.once_viewports());
  auto settled = mirror.snapshot(3, 3, true);
  hold.project(settled, allocate, resolve);
  const bool diagnostic = std::any_of(settled.state.unsupported.begin(), settled.state.unsupported.end(),
      [](const auto &ref) { return ref.reason == UnsupportedReason::UnsupportedMaterial; });
  check(diagnostic == direct_unsupported, "material diagnostic follows named texture status, not proxy target");
  if (const char *path = std::getenv("RS_ONCE_WORKER_OUT")) {
    // The mirror test has no engine root sample; supply the same root view and
    // viewport texture dimensions as an actual publication.
    for (auto *state : {&drawing.state, &live.state, &settled.state}) {
      state->root_view = RootView{};
      for (std::size_t i = 0; i < state->textures.size(); ++i) {
        auto &t = state->textures.mut(i);
        if (t.kind == TextureKind::Viewport) t.width = t.height = 0;
      }
    }
    once_test::write_once_wire(std::string(path) + "-material-" + std::to_string(default_texture) +
        std::to_string(direct_unsupported), {live.state, settled.state});
  }
}

void test_once_staged_drawing(bool complete) {
  using namespace grc::rs;
  Mirror mirror;
  mirror.set_root(kRootViewport, kRootCanvas, kRootXform);
  mirror.set_viewports(true);
  mirror.set_recover(true, true, true);
  constexpr std::uint64_t vp = 0x3000;
  mirror.viewport_create(vp, 1);
  mirror.viewport_set_size(vp, 64, 64, 1);
  mirror.viewport_set_active(vp, true, 1);
  mirror.viewport_attach_canvas(vp, kRootCanvas, 1);
  mirror.viewport_set_update_mode(vp, 1, 1);
  if (complete) {
    mirror.texture_2d_placeholder_create(500, 1);
    mirror.texture_stage_pending(501);  // an unrelated adoption is still queued
  } else {
    mirror.texture_stage_pending(500);
  }
  drawing_item(&mirror, 600, 500, 1);
  OnceHold hold;
  const auto project = [&](Captured &c) {
    hold.project(c, [&](OnceTable table) { return mirror.allocate_once_id(table); }, [](Captured &) {});
  };
  check(hold.prepare(mirror.once_viewports()), "staged drawing due");
  auto private_snapshot = mirror.snapshot(1, 1, true, true);
  project(private_snapshot);
  mirror.free_rid(600, 2);
  for (unsigned frame = 2; frame < 5; ++frame) {
    check(!hold.prepare(mirror.once_viewports()), "staged hold never redates drawing");
  }
  auto published = mirror.snapshot(5, 5, true);
  project(published);
  check(hold.engaged() == complete, "only a complete private drawing survives staged adoption");
  const auto *canvas = published.state.canvases.find(published.state.viewports.front().canvases.front().canvas);
  check(canvas && (!canvas->items.empty()) == complete, "first publication retains only a complete drawing");
}

void test_once_private_diagnostics() {
  using namespace grc::rs;
  using namespace grc::rs2;
  Mirror mirror;
  mirror.set_root(kRootViewport, kRootCanvas, kRootXform);
  mirror.set_canvas2d(3);
  mirror.canvas_light_create(800, 1);
  mirror.canvas_light_set_texture(800, 999, 1);
  mirror.canvas_light_attach_to_canvas(800, kRootCanvas, 1);
  const auto missing_light = [](const Snapshot &s) {
    return std::any_of(s.unsupported.begin(), s.unsupported.end(), [](const auto &ref) {
      return ref.reason == UnsupportedReason::CanvasLightTexture;
    });
  };
  auto private_snapshot = mirror.snapshot(1, 1, true, true);
  check(missing_light(private_snapshot.state), "private drawing detects missing light texture");
  mirror.free_rid(800, 2);
  check(!missing_light(mirror.snapshot(2, 2).state), "private drawing does not leave a sticky diagnostic");
}

void test_once_pending_map_or_light(unsigned channel, bool proxy, bool freed) {
  using namespace grc::rs;
  using namespace grc::rs2;
  Mirror mirror;
  mirror.set_root(kRootViewport, kRootCanvas, kRootXform);
  mirror.set_viewports(true);
  mirror.set_canvas2d(3);
  mirror.set_publish_pending(true);
  constexpr std::uint64_t vp = 0x3000;
  mirror.viewport_create(vp, 1);
  mirror.viewport_set_size(vp, 64, 64, 1);
  mirror.viewport_set_active(vp, true, 1);
  mirror.viewport_attach_canvas(vp, kRootCanvas, 1);
  mirror.viewport_set_update_mode(vp, 1, 1);
  PayloadPtr body;
  const auto actual = sync_copy(8, 8, 77, &body);
  auto job = std::make_shared<TextureJob>(predicted(actual));
  mirror.texture_2d_create(500, predicted(actual), nullptr, 1, job);
  std::uint64_t tex = 500;
  if (proxy) {
    mirror.texture_proxy_create(501, 500, 0, 1);
    tex = 501;
  }
  if (channel) {
    mirror.canvas_texture_create(700, 1);
    mirror.canvas_texture_set_channel(700, channel, tex, 1);
    drawing_item(&mirror, 600, 700, 1);
  } else {
    mirror.canvas_light_create(800, 1);
    mirror.canvas_light_set_texture(800, tex, 1);
    mirror.canvas_light_attach_to_canvas(800, kRootCanvas, 1);
  }
  OnceHold hold;
  std::string error;
  const auto callback = [&](std::uint64_t frame) {
    hold.prepare(mirror.once_viewports());
    auto c = mirror.snapshot(frame, frame, true);
    hold.project(c, [&](OnceTable table) { return mirror.allocate_once_id(table); },
        [&](Captured &retained) {
          bool changed = false;
          check(resolve_once_captured(retained, changed, &error), "map/light worker settles");
        });
    return c;
  };
  callback(1);
  if (freed) {
    if (channel) {
      mirror.free_rid(600, 2);
      mirror.free_rid(700, 2);
    } else {
      mirror.free_rid(800, 2);
    }
    if (proxy) mirror.free_rid(501, 2);
    mirror.free_rid(500, 2);
  }
  callback(2);
  job->finish(actual, body);
  const auto published = callback(3);
  check(hold.engaged() == freed, "pending map/light decode alone does not engage");
  const auto &viewport = published.state.viewports.front();
  const auto canvas_id = viewport.canvases.front().canvas;
  std::uint32_t map = 0;
  if (channel) {
    const auto *canvas = published.state.canvases.find(canvas_id);
    if (canvas && !canvas->items.empty()) {
      const auto *item = published.state.items.find(canvas->items.front());
      if (item && !item->commands.empty()) {
        const auto *t = published.state.textures.find(item->commands[0].tex);
        if (t) map = channel == 1 ? t->canvas.normal : t->canvas.specular;
      }
    }
  } else {
    for (const auto &light : published.state.lights) if (light.canvas == canvas_id) map = light.texture;
  }
  const auto *texture = published.state.textures.find(map);
  if (texture && texture->kind == TextureKind::Proxy)
    texture = published.state.textures.find(texture->target);
  check(texture && texture->hash == actual.hash && published.payloads.count(actual.hash),
        "drawing retains the map/light texture and body after decode");
}

void test_once_particles(int free_order) {
  using namespace grc::rs;
  using namespace grc::rs2;
  Mirror mirror;
  mirror.set_root(kRootViewport, kRootCanvas, kRootXform);
  mirror.set_viewports(true);
  Mirror::ParticlesOptions options;
  options.enabled = true;
  mirror.set_particles(options);
  constexpr std::uint64_t vp = 0x3000;
  constexpr std::uint64_t emitter = 0x900;
  mirror.viewport_create(vp, 1);
  mirror.viewport_set_size(vp, 64, 64, 1);
  mirror.viewport_set_active(vp, true, 1);
  mirror.viewport_attach_canvas(vp, kRootCanvas, 1);
  mirror.viewport_set_update_mode(vp, 1, 1);
  mirror.canvas_item_create(600, 1);
  mirror.set_parent(600, kRootCanvas, 1);
  const auto id = mirror.particles_create(emitter, 1).id;
  Mirror::ParticlesArgs mode;
  mode.i = 0;
  mirror.particles_call(emitter, Mirror::ParticlesOp::SetMode, mode, 1);
  mirror.add_particles(600, emitter, 0, 1);
  OnceHold hold;
  const auto callback = [&](uint64_t frame) {
    hold.prepare(mirror.once_viewports());
    mirror.once_inputs(hold.particles(), hold.reads_time());
    auto c = mirror.snapshot(frame, frame, true);
    hold.project(c, [&](OnceTable table) { return mirror.allocate_once_id(table); },
                 [](Captured &) {});
    mirror.once_inputs(hold.particles(), hold.reads_time());
    return c;
  };
  const auto drawing = callback(1);
  check(drawing.state.particles.size() == 1, "drawing names live emitter");
  if (free_order == 1) mirror.free_rid(emitter, 2);
  mirror.free_rid(600, 2);
  if (free_order == 2) {
    mirror.free_rid(emitter, 2);
    // If an emitter is forgotten before the held reach is supplied, no copy
    // of its command can be published.
    mirror.snapshot(2, 2);
  }
  const auto held = callback(2);
  check(hold.engaged(), "copy of particle item engaged");
  if (free_order == 0) {
    check(held.state.particles.size() == 1 && held.state.particles.front().id == id,
          "emitter named only by the copy is published live");
    mirror.free_rid(emitter, 3);
  }
  const auto final = callback(3);
  bool command = false;
  for (const auto &item : final.state.items) {
    for (const auto &cmd : item.commands) {
      if (cmd.kind == CommandKind::AddParticles && cmd.particles == id) command = true;
    }
  }
  if (free_order != 2) {
    check(command && final.state.particles.size() == 1 &&
              final.state.particles.front().status == ParticlesStatus::Freed,
          "copy names the emitter tombstone whether freed before or after engagement");
  } else {
    check(!command && final.state.particles.empty(), "forgotten emitter command omitted");
  }
}

// --- hook log ---------------------------------------------------------------------------------

void test_log_order() {
  using grc::rs::ResourceLog;
  using grc::rs::TapContext;
  TapContext ctx;
  ctx.frame = 1;
  ctx.t_ns = 1000;
  PayloadPtr b0, b1;
  const PayloadCopy c0 = sync_copy(8, 8, 1, &b0);
  const PayloadCopy c1 = sync_copy(8, 8, 2, &b1);

  ResourceLog sync;
  sync.start(0, kRootViewport);
  sync.texture_2d_create(ctx, 500, c0);
  sync.texture_2d_placeholder_create(ctx, 501);
  sync.texture_2d_create(ctx, 502, c1);
  sync.texture_replace(ctx, 501, 502);
  sync.free_rid(ctx, 500);
  const std::string expected = sync.take_lines();

  ResourceLog async;
  async.start(0, kRootViewport);
  auto j0 = std::make_shared<TextureJob>(predicted(c0));
  auto j1 = std::make_shared<TextureJob>(predicted(c1));
  PayloadCopy p0 = predicted(c0);
  p0.worker = false;  // compare the columns the synchronous log has (the worker keys are extra)
  PayloadCopy p1 = predicted(c1);
  p1.worker = false;
  async.texture_2d_create(ctx, 500, p0, false, j0);
  async.texture_2d_placeholder_create(ctx, 501);
  async.texture_2d_create(ctx, 502, p1, false, j1);
  async.texture_replace(ctx, 501, 502);
  async.free_rid(ctx, 500);
  check(async.take_lines().empty() && async.deferred_lines() > 0,
        "nothing leaves while the first line waits for its hash");
  j1->finish(c1, b1);
  check(async.take_lines().empty(), "a later finished job does not jump the queue");
  j0->finish(c0, b0);
  check(async.take_lines() == expected && async.deferred_lines() == 0,
        "once every job is done the lines are the synchronous log, in order, byte for byte");

  // the worker keys appear only on a worker line
  ResourceLog keyed;
  keyed.start(0, kRootViewport);
  auto j2 = std::make_shared<TextureJob>(predicted(c0));
  j2->finish(c0, b0);
  keyed.texture_2d_create(ctx, 500, predicted(c0), false, j2);
  const std::string line = keyed.take_lines();
  check(line.find("\"worker\":true,\"hook_ns\":5,\"dup_ns\":1") != std::string::npos &&
            line.find(c0.hash) != std::string::npos,
        "a worker line carries its hash and the trailing worker keys");
  check(expected.find("\"worker\"") == std::string::npos, "a synchronous line has no worker keys");
}

// A loader can create rows in the gap between snapshot and projection. Test
// both the initial copy and aliases first needed by a later resource mutation.
void test_once_snapshot_ids(bool threaded, bool free_holder) {
  using namespace grc::rs;
  using namespace grc::rs2;
  Mirror mirror;
  mirror.set_root(kRootViewport, kRootCanvas, kRootXform);
  mirror.set_viewports(true);
  mirror.set_canvas2d(3);
  constexpr std::uint64_t vp = 0x3000, inner = 0x3001, canvas = 0x4000, inner_canvas = 0x4001;
  const auto create_viewport = [&](auto rid, auto parent, std::uint64_t frame) {
    mirror.viewport_create(rid, frame);
    mirror.viewport_set_size(rid, 64, 64, frame);
    mirror.viewport_set_parent_viewport(rid, parent, frame);
    mirror.viewport_set_active(rid, true, frame);
  };
  create_viewport(vp, kRootViewport, 1);
  create_viewport(inner, vp, 1);
  mirror.canvas_create(canvas, 1);
  mirror.canvas_create(inner_canvas, 1);
  mirror.viewport_attach_canvas(vp, canvas, 1);
  mirror.viewport_attach_canvas(inner, inner_canvas, 1);
  mirror.viewport_set_update_mode(vp, 1, 1);
  mirror.texture_proxy_create(400, 0, inner, 1);
  drawing_item(&mirror, 600, 400, 1);
  mirror.set_parent(600, canvas, 1);
  const auto shader = [](const std::string &code) {
    ShaderCodeInput input;
    input.copy.status = "ok";
    input.copy.mode = "canvas_item";
    input.copy.code_bytes = code.size();
    auto body = std::make_shared<PayloadBytes>(encode_payload(code));
    input.copy.hash = grc::sha256_hex(body->data(), body->size());
    input.copy.payload_bytes = body->size();
    input.bytes = body;
    return input;
  };
  const auto original_shader = shader("shader_type canvas_item;\nvoid fragment() { COLOR = vec4(1.0); }\n");
  const auto changed_shader = shader("shader_type canvas_item;\nvoid fragment() { COLOR = vec4(0.5); }\n");
  PayloadPtr body, changed_body;
  const auto image = sync_copy(8, 8, 77, &body);
  const auto changed_image = sync_copy(8, 8, 99, &changed_body);
  for (std::uint64_t i : {0, 1}) {
    mirror.texture_2d_create(500 + i, image, body, 1);
    mirror.mesh_create(700 + i, 1);
    mirror.shader_create_from_code(800 + i, original_shader, 1);
    mirror.material_create_from_shader(900 + i, 800 + i, 1);
    drawing_item(&mirror, 610 + i, 500 + i, 1);
    mirror.set_parent(610 + i, canvas, 1);
    mirror.add_mesh(610 + i, 700 + i, kRootXform, kRed, 0, 1);
    mirror.set_material(610 + i, 900 + i, 1);
  }
  OnceHold hold;
  std::vector<Snapshot> states;
  const auto callback = [&](std::uint64_t frame, const std::function<void()> &gap = {}) {
    hold.prepare(mirror.once_viewports());
    Mirror::OnceIds ids(hold.reservation_counts());
    auto c = mirror.snapshot(frame, frame, true, false, &ids);
    if (gap) {
      if (threaded) {
        std::thread loader(gap);
        loader.join();
      } else {
        gap();
      }
    }
    hold.project(c, [&](OnceTable table) { return ids.allocate(table); }, [](Captured &) {});
    ids.finish();
    states.push_back(std::move(c.state));
  };
  callback(1);
  if (free_holder) {
    // A prior drawing was trimmed by prepare; the snapshot no longer has its
    // holder. Leave that track alone until the next prepare releases it.
    hold.prepare(mirror.once_viewports());
    std::thread loader([&] { mirror.free_rid(vp, 2); });
    loader.join();
    Mirror::OnceIds ids(hold.reservation_counts());
    auto c = mirror.snapshot(2, 2, true, false, &ids);
    hold.project(c, [&](OnceTable table) { return ids.allocate(table); }, [](Captured &) {});
    ids.finish();
    check(!hold.engaged(), "freed holder does not engage a copy");
    states.push_back(std::move(c.state));
    callback(3);
    check(hold.empty(), "freed holder released on next prepare");
  } else {
    const auto mutate = [&](std::uint64_t i, std::uint64_t frame) {
      mirror.texture_2d_update(500 + i, changed_image, changed_body, 0, frame);
      mirror.mesh_clear(700 + i, frame);
      mirror.shader_set_code(800 + i, changed_shader, frame);
      mirror.material_set_shader(900 + i, 800 + i, frame);
    };
    const auto create = [&](std::uint64_t offset, std::uint64_t frame) {
      mirror.canvas_create(10000 + offset, frame);
      mirror.canvas_item_create(11000 + offset, frame);
      mirror.set_parent(11000 + offset, kRootCanvas, frame);
      mirror.texture_2d_create(12000 + offset, image, body, frame);
      mirror.mesh_create(13000 + offset, frame);
      mirror.shader_create_from_code(14000 + offset, original_shader, frame);
      mirror.material_create_from_shader(15000 + offset, 14000 + offset, frame);
      create_viewport(16000 + offset, kRootViewport, frame);
    };
    mutate(0, 2);
    callback(2, [&] { create(0, 2); });
    check(hold.engaged(), "first copied drawing engaged");
    callback(3);
    mutate(1, 4);
    callback(4, [&] { create(1, 4); });
    callback(5);
    // Every introduced ID must exceed every earlier ID of its table, including
    // rows created by the loader whose hooks ran after the snapshot was taken.
    const auto ordered = [&](const auto &before, const auto &after, const char *name) {
      std::uint32_t high = 0;
      for (const auto &row : before) high = std::max(high, row.id);
      for (const auto &row : after) {
        if (std::none_of(before.begin(), before.end(), [&](const auto &old) { return old.id == row.id; }))
          check(row.id > high, (std::string("once snapshot allocation order: ") + name).c_str());
      }
    };
    for (std::size_t i = 1; i < states.size(); ++i) {
      const auto &before = states[i - 1];
      const auto &after = states[i];
      ordered(before.canvases, after.canvases, "canvas");
      ordered(before.items, after.items, "item");
      ordered(before.textures, after.textures, "texture");
      ordered(before.meshes, after.meshes, "mesh");
      ordered(before.shaders, after.shaders, "shader");
      ordered(before.materials, after.materials, "material");
      ordered(before.viewports, after.viewports, "viewport");
    }
    OnceHold::IdCounts before{};
    for (std::size_t i = 0; i < before.size(); ++i) before[i] = mirror.allocate_once_id(static_cast<OnceTable>(i));
    for (unsigned i = 0; i < 1000; ++i) {
      hold.prepare(mirror.once_viewports());
      Mirror::OnceIds ids(hold.reservation_counts());
      auto c = mirror.snapshot(6 + i, 6 + i, true, false, &ids);
      hold.project(c, [&](OnceTable table) { return ids.allocate(table); }, [](Captured &) {});
      ids.finish();
    }
    for (std::size_t i = 0; i < before.size(); ++i)
      check(mirror.allocate_once_id(static_cast<OnceTable>(i)) == before[i] + 1, "resting copy returns unused ID ranges");
  }
  if (const char *path = std::getenv("RS_ONCE_IDS_OUT"))
    once_test::write_once_wire(std::string(path) + (free_holder ? "-freed" : threaded ? "-thread" : "-gap"), states);
}

// Another thread changes an input and requests a new drawing after prepare has
// read the viewports. The snapshot has the new sequence, so it must not carry
// the inputs of the old drawing: a viewer would honour it and never redraw.
void test_once_redraw_gap(bool engaged) {
  using namespace grc::rs;
  using namespace grc::rs2;
  Mirror mirror;
  mirror.set_root(kRootViewport, kRootCanvas, kRootXform);
  mirror.set_viewports(true);
  mirror.set_canvas2d(3);
  constexpr std::uint64_t vp = 0x3000, canvas = 0x4000, item = 600;
  mirror.viewport_create(vp, 1);
  mirror.viewport_set_size(vp, 64, 64, 1);
  mirror.viewport_set_parent_viewport(vp, kRootViewport, 1);
  mirror.viewport_set_active(vp, true, 1);
  mirror.canvas_create(canvas, 1);
  mirror.viewport_attach_canvas(vp, canvas, 1);
  mirror.viewport_set_update_mode(vp, 1, 1);
  PayloadPtr body;
  mirror.texture_2d_create(500, sync_copy(8, 8, 77, &body), body, 1);
  drawing_item(&mirror, item, 500, 1);
  mirror.set_parent(item, canvas, 1);
  OnceHold hold;
  std::vector<Snapshot> states;
  const auto callback = [&](std::uint64_t frame, const std::function<void()> &gap = {}) {
    hold.prepare(mirror.once_viewports());
    if (gap) {
      std::thread other(gap);
      other.join();
    }
    Mirror::OnceIds ids(hold.reservation_counts());
    auto c = mirror.snapshot(frame, frame, true, false, &ids);
    hold.project(c, [&](OnceTable table) { return ids.allocate(table); }, [](Captured &) {});
    ids.finish();
    states.push_back(std::move(c.state));
  };
  // What a viewer draws for the held viewport: the red of the item it reaches.
  const auto shown = [&]() -> std::pair<std::uint64_t, float> {
    const auto &s = states.back();
    for (const auto &v : s.viewports) {
      if (!v.once_seq) continue;
      for (const auto &c : s.canvases) {
        if (c.id != v.canvases.at(0).canvas) continue;
        for (const auto &i : s.items) if (i.id == c.items.at(0)) return std::pair<std::uint64_t, float>(v.once_seq, i.modulate[0]);
      }
    }
    return std::pair<std::uint64_t, float>(0, -1.0f);
  };
  const auto red = [&](float value, std::uint64_t frame) {
    mirror.set_modulate(item, Color4{value, 1, 1, 1}, frame);
  };
  callback(1);
  callback(2);
  if (engaged) {
    red(0.5f, 3);
    callback(3);
    check(hold.engaged() && shown().second == 1.0f, "copy keeps the first drawing");
  }
  const auto first = shown().first;
  callback(4, [&] {
    red(0.25f, 4);
    mirror.viewport_set_update_mode(vp, 1, 4);
  });
  check(shown().first > first && shown().second == 0.25f, "new sequence carries the live inputs");
  check(!hold.engaged(), "redraw in the gap releases the copy");
  const auto drawings = hold.counters().drawings;
  callback(5);
  check(hold.counters().drawings == drawings + 1, "next callback records the drawing");
  red(0.75f, 6);
  callback(6);
  check(hold.engaged() && shown().second == 0.25f, "copy keeps the new drawing");
  if (const char *path = std::getenv("RS_ONCE_IDS_OUT"))
    once_test::write_once_wire(std::string(path) + (engaged ? "-redraw-engaged" : "-redraw"), states);
}

}  // namespace

int main() {
  if (const char *only = std::getenv("RS_ONCE_IDS_ONLY")) {
    test_once_snapshot_ids(false, std::string(only) == "freed");
    return g_failures ? 1 : 0;
  }
  test_once_snapshot_ids(false, false);
  test_once_snapshot_ids(true, false);
  test_once_snapshot_ids(true, true);
  for (bool engaged : {false, true}) test_once_redraw_gap(engaged);
  test_live_basis_without_hello();
  test_basis_lookup_only(false);
  test_basis_lookup_only(true);
  test_astc_jobs();
  test_astc_winner();
  test_astc_reduced_jobs();
  test_astc_reduced_eager();
  test_astc_mirror();
  test_astc_over_limit();
  test_basis_prepare_result();
  test_live_basis_copy_settlement();
  test_live_basis_obsolete_work();
  test_preview_current();
  test_parse();
  test_pool();
  test_pool_bounded_admission();
  test_submit_front();
  test_entry_delay();
  test_stop_race();
  test_job();
  test_holdback_equals_sync();
  test_holdback_newest_ready_wins();
  test_holdback_finish_and_fault();
  test_mispredict();
  test_mirror_stats_and_free();
  test_once_freed_pending(false);
  test_once_freed_pending(true);
  for (bool defaults : {false, true})
    for (bool direct : {false, true}) test_once_pending_material(defaults, direct);
  test_once_staged_drawing(true);
  test_once_staged_drawing(false);
  test_once_private_diagnostics();
  for (unsigned channel = 0; channel < 3; ++channel)
    for (bool proxy : {false, true})
      for (bool freed : {false, true}) test_once_pending_map_or_light(channel, proxy, freed);
  test_once_particles(0);
  test_once_particles(1);
  test_once_particles(2);
  test_log_order();
  if (g_failures != 0) {
    std::fprintf(stderr, "%d failure(s)\n", g_failures);
    return 1;
  }
  std::printf("rs_texture_worker: all tests passed\n");
  return 0;
}

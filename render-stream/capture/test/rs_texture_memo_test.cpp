// The session memo of texture derivations (rs_texture_memo.h).
#include <algorithm>
#include <chrono>
#include <thread>

#include "rs_payload_recipe.h"
#include "rs_texture_memo.h"
#include "rs_texture_worker.h"
#include "rs_texture_source_fixture.h"

namespace {
void lazy() {
  set_recipe_policy(true, 0);
  set_decoded_demand(DecodedDemand::from_hello("block", "s3tc", "native"));
}
void eager() { set_decoded_demand(DecodedDemand::from_hello("decoded", "none", "native")); }

void add_opacity(Texture *t, std::size_t size = 4096) {
  std::vector<std::uint8_t> map(size);
  std::mt19937 rng(unsigned(t->copy.width));
  for (auto &b : map) b = std::uint8_t(rng());
  t->copy.opacity_bytes = std::make_shared<PayloadBytes>(std::move(map));
  t->copy.opacity_hash = grc::sha256_hex(t->copy.opacity_bytes->data(), size);
  t->copy.opacity_payload_bytes = size;
}
PayloadPtr fresh_block(const Texture &t) {
  const auto bytes = identity_of(t.copy.block_bytes, InflateSite::Get);
  return std::make_shared<PayloadBytes>(bytes->begin(), bytes->end());
}
bool same_facts(const PayloadCopy &a, const PayloadCopy &b) {
  return TextureJob::same_facts(a, b) && a.hash == b.hash && a.block_hash == b.block_hash &&
         a.block_format == b.block_format && a.block_payload_bytes == b.block_payload_bytes &&
         a.opacity_hash == b.opacity_hash && a.opacity_payload_bytes == b.opacity_payload_bytes;
}

void repeat() {
  lazy();
  set_preview_page_sizes(std::uint64_t(1) << 31);
  TextureMemo memo;
  memo.start(true);
  auto t = std::make_unique<Texture>(256, 128);
  add_opacity(t.get());
  t->copy.decode_ns = 5;
  memo.remember(t->copy, t->body);
  const PayloadCopy first = t->copy;
  const PayloadPtr block = fresh_block(*t);
  PayloadCopy copy;
  PayloadPtr bytes;
  // While the texture lives, its own bodies.
  EXPECT(memo.recall(first.block_hash, block, &copy, &bytes));
  EXPECT(bytes == t->body && copy.block_bytes == t->copy.block_bytes && copy.opacity_bytes == t->copy.opacity_bytes);
  EXPECT(same_facts(copy, first) && copy.decode_ns == 0 && decodes == 0);

}

void reload() {
  lazy();
  TextureMemo memo;
  memo.start(true);
  std::string hash, block_hash;
  PayloadPtr block;
  std::vector<std::uint8_t> pixels;
  PayloadCopy first;
  {
    Texture t(256, 128);
    add_opacity(&t);
    memo.remember(t.copy, t.body);
    block = fresh_block(t);
    first = t.copy;
    first.block_bytes.reset();
    pixels = t.pixels;
  }
  PayloadCopy copy;
  PayloadPtr bytes;
  EXPECT(memo.recall(first.block_hash, block, &copy, &bytes));
  EXPECT(decodes == 0 && unmade(bytes) && bytes->capacity() == 0 && bytes->held_bytes() == 0);
  EXPECT(same_facts(copy, first) && copy.block_bytes->coded() && recipe_block(bytes) == copy.block_bytes);
  EXPECT(bytes->decoded_from->previews && bytes->decoded_from->previews->find(32));
  EXPECT(materialized(bytes) && identity_of(bytes, InflateSite::Get)->size() == std::size_t(first.payload_bytes));
  EXPECT(memo.stats().hits == 1 && memo.stats().bytes_skipped == std::uint64_t(first.payload_bytes));
  // A receiver that needs the bytes: the whole derivation.
  eager();
  bytes.reset();
  PayloadCopy other;
  PayloadPtr none;
  EXPECT(!memo.recall(first.block_hash, block, &other, &none) && !none && other.hash.empty());
  // Unless the payload itself is still held.
  Texture held(256, 128);
  memo.remember(held.copy, held.body);
  EXPECT(memo.recall(first.block_hash, block, &other, &none) && none == held.body && !none->recipe);
  memo.stop();
  EXPECT(!memo.recall(first.block_hash, block, &other, &none) && memo.stats().bytes == 0);
}

void refusals() {
  lazy();
  TextureMemo memo;
  memo.start(false);  // a sabotage
  Texture t(64, 64);
  memo.remember(t.copy, t.body);
  EXPECT(memo.stats().entries == 0);
  memo.start(true);
  PayloadCopy failed_copy = t.copy;
  failed_copy.status = "unsupported";
  memo.remember(failed_copy, t.body);
  memo.remember(t.copy, nullptr);
  EXPECT(memo.stats().entries == 0);
}

// A payload that could not be made for a while is still known.
void temporary_failure() {
  lazy();
  TextureMemo memo;
  memo.start(true);
  auto t = std::make_unique<Texture>(68, 64);
  memo.remember(t->copy, t->body);
  const std::string key = t->copy.block_hash;
  const PayloadPtr block = fresh_block(*t);
  set_block_decoder([](const DecodedShape &, const std::uint8_t *, std::size_t) { return DecodedPixels{}; });
  EXPECT(!materialized(t->body));
  set_block_decoder(&fake_decode);
  PayloadCopy copy;
  PayloadPtr bytes;
  EXPECT(memo.recall(key, block, &copy, &bytes) && bytes == t->body);
  t.reset();
  bytes.reset();
  EXPECT(memo.recall(key, block, &copy, &bytes) && unmade(bytes) && materialized(bytes) != nullptr);
}

// A block payload the coding does not shrink: never tried again, and a shared one never written to.
void incompressible() {
  lazy();
  TextureMemo memo;
  memo.start(true);
  auto t = std::make_unique<Texture>(256, 256, kDxt5, true, true);
  EXPECT(!t->copy.block_bytes->coded() && t->copy.block_bytes->rest_tried && t->body->recipe);
  memo.remember(t->copy, t->body);
  const std::string key = t->copy.block_hash;
  const PayloadPtr one = fresh_block(*t), two = fresh_block(*t), three = fresh_block(*t);
  reset_rest_stats();
  std::vector<std::thread> threads;
  std::atomic<int> hits{0};
  for (const PayloadPtr &block : {one, two}) {
    threads.emplace_back([&memo, &key, &hits, &t, block] {
      for (int i = 0; i < 50; ++i) {
        PayloadCopy copy;
        PayloadPtr bytes;
        if (memo.recall(key, block, &copy, &bytes) && copy.block_bytes == t->copy.block_bytes) ++hits;
      }
    });
  }
  for (auto &thread : threads) thread.join();
  EXPECT(hits == 100 && rest_stats().not_smaller == 0);
  t.reset();
  PayloadCopy copy;
  PayloadPtr bytes;
  EXPECT(memo.recall(key, three, &copy, &bytes) && copy.block_bytes == three && three->rest_tried);
  EXPECT(rest_stats().not_smaller == 0);
}

void limits() {
  lazy();
  set_preview_page_sizes(0);
  TextureMemo memo;
  memo.start(true);
  Texture t(64, 64);
  for (std::size_t i = 0; i < TextureMemo::kMaxEntries + 3; ++i) {
    t.copy.block_hash = std::to_string(i);
    memo.remember(t.copy, t.body);
  }
  EXPECT(memo.stats().entries == TextureMemo::kMaxEntries && memo.stats().evicted == 3);
  memo.start(true);
  constexpr std::size_t kPart = TextureMemo::kMaxBytes / 4;
  std::vector<PayloadPtr> held;
  std::vector<std::weak_ptr<const PayloadBytes>> kept;
  for (int i = 0; i < 4; ++i) {
    // A compressible map with room to grow by its second coding.
    std::vector<std::uint8_t> map(kPart);
    const std::uint8_t gom1[8] = {0x47, 0x4F, 0x4D, 0x31, 0x0D, 0x0A, 0x1A, 0x0A};
    std::mt19937 rng(unsigned(i) + 1);
    for (auto &b : map) b = std::uint8_t(rng() & 0x7f);
    std::copy(gom1, gom1 + 8, map.begin());
    PayloadPtr body = std::make_shared<PayloadBytes>(std::move(map));
    code_at_rest(&body);
    EXPECT(body->coded());
    held.push_back(body);
    kept.push_back(body);
    t.copy.opacity_bytes = body;
    t.copy.block_hash = "map" + std::to_string(i);
    memo.remember(t.copy, t.body);
  }
  const auto before = memo.stats();
  EXPECT(before.entries == 4 && before.bytes <= TextureMemo::kMaxBytes);
  const auto queue = make_sibling_queue([](std::function<void()> work) { work(); return true; });
  for (const auto &body : held) EXPECT(start_sibling(body, queue, SiblingPriority::Published) && sibling_held_bytes(body) > 0);
  const std::uint64_t each = held[3]->held_bytes() + sibling_held_bytes(held[3]);
  held.clear();
  t.copy.opacity_bytes.reset();
  // Nothing has called the memo since the maps grew.
  const auto alive = std::count_if(kept.begin(), kept.end(), [](const auto &body) { return !body.expired(); });
  EXPECT(alive > 0 && std::uint64_t(alive) * each <= TextureMemo::kMaxBytes);
  const auto after = memo.stats();
  EXPECT(after.entries == std::uint64_t(alive));
  EXPECT(after.entries < 4 && after.bytes <= TextureMemo::kMaxBytes);
}

void race() {
  lazy();
  TextureMemo memo;
  memo.start(true);
  std::vector<std::thread> threads;
  for (int i = 0; i < 4; ++i) {
    threads.emplace_back([&memo, i] {
      for (int round = 0; round < 40; ++round) {
        Texture t(64 + 4 * std::uint32_t((round + i) % 3), 64, kDxt5, true, round % 2 != 0);
        PayloadCopy copy;
        PayloadPtr bytes;
        if (memo.recall(t.copy.block_hash, fresh_block(t), &copy, &bytes)) {
          const PayloadPtr block = recipe_block(bytes);
          if (copy.hash != t.copy.hash || (block != nullptr && block != copy.block_bytes)) std::abort();
          if (round % 7 == 0 && !materialized(bytes)) std::abort();
        } else memo.remember(t.copy, t.body);
      }
    });
  }
  for (auto &t : threads) t.join();
  EXPECT(memo.stats().hits > 0);
}

void bench() {
  lazy();
  TextureMemo memo;
  memo.start(true);
  auto t = std::make_unique<Texture>(4096, 4096);
  memo.remember(t->copy, t->body);
  const PayloadPtr block = fresh_block(*t);
  const std::string key = t->copy.block_hash;
  PayloadCopy eager_copy = t->copy;
  t.reset();
  eager_copy.block_bytes = nullptr;
  const auto ms = [](auto &&work) {
    const auto t0 = std::chrono::steady_clock::now();
    work();
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
  };
  PayloadCopy copy;
  PayloadPtr bytes;
  const double hash = ms([&] { grc::sha256_hex(block->data(), block->size()); });
  const double hit = ms([&] { memo.recall(key, block, &copy, &bytes); });
  const double live = ms([&] { memo.recall(key, block, &copy, &bytes); });
  const double made = ms([&] { materialized(bytes); });
  std::printf("4096x4096 repeat: block hash %.1f ms, recall %.1f ms with the block coded again, %.3f ms while it is held; "
              "whole payload %.1f ms (decoder stand-in)\n", hash, hit, live, made);
}
}  // namespace

int main(int argc, char **) {
  set_rest_config({RestCoding::Zstd, false, RestCoding::Gzip});
  set_block_decoder(&fake_decode);
  repeat();
  reload();
  refusals();
  temporary_failure();
  incompressible();
  limits();
  race();
  if (argc > 1) bench();
  std::printf("%d passed, %d failed\n", passed.load(), failed.load());
  return failed != 0;
}

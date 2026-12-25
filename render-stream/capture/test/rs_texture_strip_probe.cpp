// Runs inside the Godot release template: the engine's decoders on whole images, on strips of block
// rows, for payloads made again from a recipe, and on several threads at once. Prints one line per format, then a verdict line.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <random>
#include <thread>
#include <vector>

#include "iface.h"
#include "rs_payload_recipe.h"
#include "rs_payload_rest.h"
#include "rs_resource_log.h"
#include "rs_sha256.h"
#include "rs_texture_decode.h"
#include "rs_texture_payload.h"
#include "rs_texture_source.h"

using namespace grc;
namespace {

rs::DecodedPixels decode(const rs::DecodedShape &shape, const std::uint8_t *data, std::size_t size) {
  rs::DecodedImage image = rs::texture_decode_bytes(shape.block_format, std::int32_t(shape.width),
      std::int32_t(shape.height), shape.mipmaps, data, size);
  return {std::move(image.hold), image.data, std::size_t(image.data_size)};
}

std::vector<std::uint8_t> blocks(std::uint32_t width, std::uint32_t height, std::size_t block, unsigned seed) {
  std::mt19937 rng(seed);
  std::vector<std::uint8_t> out((width + 3) / 4 * ((height + 3) / 4) * block);
  for (auto &b : out) b = std::uint8_t(rng());
  return out;
}

bool check(std::int64_t format, std::uint32_t width, std::uint32_t height) {
  const std::size_t block = rs::block_strip_bytes(format);
  const std::int64_t target = rs::decode_target_format(format);
  const auto data = blocks(width, height, block, unsigned(format * 1000 + width));
  const std::string meta = rs::payload_meta(rs::image_format_name(format), width, height, false, std::int64_t(data.size()));
  auto payload = std::make_shared<rs::PayloadBytes>();
  rs::payload_header(meta, data.size(), payload.get());
  payload->insert(payload->end(), data.begin(), data.end());
  rs::PayloadPtr body = payload;
  rs::code_at_rest(&body);
  const rs::DecodedShape shape{format, target, width, height, false};
  const rs::DecodedPixels whole = decode(shape, data.data(), data.size());
  const std::int64_t expected = rs::expected_data_bytes(target, width, height, false);
  if (whole.data == nullptr || std::int64_t(whole.size) != expected) return false;
  const std::size_t row = whole.size / height;
  for (std::uint32_t begin = 0; begin < height; begin += 3) {
    for (std::uint32_t end : {begin + 1, begin + 6, height}) {
      if (end > height) continue;
      const rs::RowStrip strip = rs::decode_rows(body, shape, begin, end);
      if (strip.pixels.data == nullptr || strip.first > begin || strip.first + strip.count < end ||
          std::memcmp(strip.pixels.data, whole.data + strip.first * row, strip.count * row) != 0) return false;
    }
  }
  return true;
}

// A decoded payload held as a recipe and made again is the payload the first decode gave, mipmaps
// included: the body is checked against the first one's hash.
bool check_recipe(std::int64_t format, std::uint32_t width, std::uint32_t height) {
  const std::size_t block = rs::block_strip_bytes(format);
  std::size_t size = 0;
  for (std::uint32_t w = width, h = height;; w = std::max(1u, w / 2), h = std::max(1u, h / 2)) {
    size += std::size_t((w + 3) / 4) * ((h + 3) / 4) * block;
    if (w == 1 && h == 1) break;
  }
  std::mt19937 rng(unsigned(format) * 31 + height);
  std::vector<std::uint8_t> data(size);
  for (auto &b : data) b = std::uint8_t(rng());
  const std::int64_t target = rs::decode_target_format(format);
  const rs::DecodedPixels first = decode({format, target, width, height, true}, data.data(), data.size());
  if (first.data == nullptr) return false;
  const auto payload = [&](std::int64_t f, const std::uint8_t *d, std::size_t n) {
    auto out = std::make_shared<rs::PayloadBytes>();
    rs::payload_header(rs::payload_meta(rs::image_format_name(f), width, height, true, std::int64_t(n)), n, out.get());
    out->insert(out->end(), d, d + n);
    return out;
  };
  const auto body = payload(target, first.data, first.size), source = payload(format, data.data(), data.size());
  rs::PayloadCopy copy;
  copy.source_format = format;
  copy.format = target;
  copy.width = width;
  copy.height = height;
  copy.mipmaps = true;
  copy.hash = sha256_hex(body->data(), body->size());
  copy.payload_bytes = std::int64_t(body->size());
  copy.block_format = rs::image_format_name(format);
  copy.block_hash = sha256_hex(source->data(), source->size());
  copy.block_bytes = source;
  rs::code_at_rest(&copy.block_bytes);
  const rs::PayloadPtr made = rs::materialized(rs::make_recipe(&copy, nullptr));
  const auto whole = rs::identity_of(made, rs::InflateSite::Get);
  return whole != nullptr && whole->size() == body->size() && std::memcmp(whole->data(), body->data(), body->size()) == 0;
}

double decode_ms(std::int64_t format, std::uint32_t side) {
  const auto data = blocks(side, side, rs::block_strip_bytes(format), 7);
  const rs::DecodedShape shape{format, rs::decode_target_format(format), side, side, false};
  const auto t0 = std::chrono::steady_clock::now();
  const auto pixels = decode(shape, data.data(), data.size());
  const auto t1 = std::chrono::steady_clock::now();
  return pixels.data ? std::chrono::duration<double, std::milli>(t1 - t0).count() : -1;
}

void run(void *, GDExtensionInitializationLevel level) {
  if (level != GDEXTENSION_INITIALIZATION_SCENE) return;
  rs::texture_decode_set_enabled(true);
  rs::set_block_decoder(&decode);
  rs::set_rest_config({rs::RestCoding::Zstd, false, rs::RestCoding::Identity});
  bool ok = true;
  int formats = 0;
  for (std::int64_t format = 0; format < rs::image_format_count(); ++format) {
    if (rs::block_strip_bytes(format) == 0) continue;
    ++formats;
    bool same = true;
    for (const auto &[w, h] : {std::pair{64u, 48u}, {61u, 47u}, {4u, 4u}, {3u, 9u}, {130u, 2u}}) same = check(format, w, h) && same;
    for (const auto &[w, h] : {std::pair{64u, 48u}, {61u, 47u}, {4u, 4u}}) same = check_recipe(format, w, h) && same;
    std::printf("strips %s: %s\n", rs::image_format_name(format), same ? "equal" : "DIFFERENT");
    ok = ok && same;
  }
  // Every format at once on eight threads: a decoder with shared state would differ from itself.
  bool threads_ok[8] = {};
  std::vector<std::thread> threads;
  for (int t = 0; t < 8; ++t) {
    threads.emplace_back([t, &threads_ok] {
      bool same = true;
      for (int round = 0; round < 20; ++round) {
        for (std::int64_t format = 0; format < rs::image_format_count(); ++format) {
          if (rs::block_strip_bytes(format) != 0) {
            same = check(format, 64 + std::uint32_t(t), 32) && check_recipe(format, 64 + std::uint32_t(t), 32) && same;
          }
        }
      }
      threads_ok[t] = same;
    });
  }
  for (auto &t : threads) t.join();
  for (bool same : threads_ok) ok = ok && same;
  std::printf("bptc 2048x2048 decode %.1f ms, dxt5 %.1f ms\n", decode_ms(22, 2048), decode_ms(19, 2048));
  std::printf("verified %d block formats: %s\n", formats, ok ? "ok" : "FAILED");
  std::fflush(stdout);
}
void stop(void *, GDExtensionInitializationLevel) {}
}  // namespace

extern "C" __attribute__((visibility("default"))) GDExtensionBool strip_probe_init(
    GDExtensionInterfaceGetProcAddress get_proc_address, GDExtensionClassLibraryPtr library,
    GDExtensionInitialization *init) {
  if (!iface_load(get_proc_address, library)) return 0;
  init->minimum_initialization_level = GDEXTENSION_INITIALIZATION_SCENE;
  init->userdata = nullptr;
  init->initialize = run;
  init->deinitialize = stop;
  return 1;
}

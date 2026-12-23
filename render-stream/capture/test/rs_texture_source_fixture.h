// A block texture as the capture's worker leaves it, with a stand-in for the engine's decoder.
#ifndef GRC_TEST_RS_TEXTURE_SOURCE_FIXTURE_H
#define GRC_TEST_RS_TEXTURE_SOURCE_FIXTURE_H
#include <atomic>
#include <cstdio>
#include <random>

#include "rs_payload_rest.h"
#include "rs_resource_log.h"
#include "rs_sha256.h"
#include "rs_texture_payload.h"
#include "rs_texture_preview_producer.h"
#include "rs_texture_source.h"

using namespace grc::rs;
namespace rs2 = grc::rs2;
namespace {
std::atomic<int> passed{0}, failed{0};
#define EXPECT(c) do { if (c) ++passed; else { ++failed; std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); } } while (0)

constexpr std::int64_t kDxt5 = 19, kAstc = 35, kRgba8 = 5;
std::atomic<std::uint64_t> decoded_rows{0}, decodes{0};

// Each texel is one byte of its 16-byte block, repeated over the channels with the row mixed in.
DecodedPixels fake_decode(const DecodedShape &s, const std::uint8_t *data, std::size_t size) {
  const std::size_t across = (s.width + 3) / 4;
  if (size < across * ((s.height + 3) / 4) * 16) return {};
  auto out = std::make_shared<std::vector<std::uint8_t>>(std::size_t(s.width) * s.height * 4);
  for (std::uint32_t y = 0; y < s.height; ++y) {
    for (std::uint32_t x = 0; x < s.width; ++x) {
      const std::uint8_t v = data[(y / 4 * across + x / 4) * 16 + (y % 4) * 4 + x % 4];
      std::uint8_t *p = out->data() + (std::size_t(y) * s.width + x) * 4;
      p[0] = v; p[1] = std::uint8_t(v * 3); p[2] = std::uint8_t(v ^ 0x5a); p[3] = std::uint8_t(v | 1);
    }
  }
  decoded_rows += s.height;
  ++decodes;
  return {out, out->data(), out->size()};
}

PayloadPtr payload(std::int64_t format, std::uint32_t w, std::uint32_t h, const std::uint8_t *data,
                   std::size_t size, std::string *hash) {
  const std::string meta = payload_meta(image_format_name(format), w, h, false, std::int64_t(size));
  auto out = std::make_shared<PayloadBytes>();
  payload_header(meta, size, out.get());
  out->insert(out->end(), data, data + size);
  *hash = grc::sha256_hex(out->data(), out->size());
  return out;
}

struct Texture {
  PayloadCopy copy;
  PayloadPtr body;
  std::vector<std::uint8_t> pixels;
  Texture(std::uint32_t w, std::uint32_t h, std::int64_t block_format = kDxt5, bool previews = true, bool noise = false) {
    std::mt19937 rng(w * 7 + h);
    std::vector<std::uint8_t> block((w + 3) / 4 * ((h + 3) / 4) * 16);
    for (std::size_t i = 0; i < block.size(); ++i) block[i] = std::uint8_t(noise ? rng() : i / 512 + rng() % 4);
    const DecodedPixels made = fake_decode({block_format, kRgba8, w, h, false}, block.data(), block.size());
    pixels.assign(made.data, made.data + made.size);
    copy.status = "ok";
    copy.source_format = block_format;
    copy.format = kRgba8;
    copy.width = w; copy.height = h;
    copy.mipmaps_known = true;
    copy.block_format = image_format_name(block_format);
    copy.block_bytes = payload(block_format, w, h, block.data(), block.size(), &copy.block_hash);
    copy.block_payload_bytes = std::int64_t(copy.block_bytes->size());
    body = payload(kRgba8, w, h, pixels.data(), pixels.size(), &copy.hash);
    copy.payload_bytes = std::int64_t(body->size());
    rest_payloads(&copy, &body, previews);
    decoded_rows = decodes = 0;
  }
  PreviewSource source() const {
    PreviewSource s;
    s.body = body; s.id = 1; s.version = 1; s.published_frame = 1;
    s.hash = copy.hash; s.format = "RGBA8";
    s.width = s.logical_width = std::uint32_t(copy.width);
    s.height = s.logical_height = std::uint32_t(copy.height);
    return s;
  }
};

}  // namespace
#endif

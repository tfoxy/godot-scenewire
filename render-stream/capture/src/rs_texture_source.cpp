#include "rs_texture_source.h"

#include <algorithm>
#include <atomic>
#include <cstring>

#include "rs_payload_recipe.h"
#include "rs_payload_rest.h"
#include "rs_resource_log.h"
#include "rs_texture_payload.h"

namespace grc::rs {
namespace {

std::atomic<BlockDecoder> g_decoder{nullptr};
std::atomic<std::uint64_t> g_page_sizes{0};

std::uint32_t u32(const std::uint8_t *p) {
  return std::uint32_t(p[0]) | (std::uint32_t(p[1]) << 8) | (std::uint32_t(p[2]) << 16) |
         (std::uint32_t(p[3]) << 24);
}

// Where the data of a whole GRT1 payload starts; 0 when `data` is not one. At least 16 bytes and the
// meta must be readable.
std::size_t data_offset(const std::uint8_t *data, std::size_t size) {
  if (size < 16 || std::memcmp(data, kPayloadMagic, sizeof(kPayloadMagic)) != 0) return 0;
  const std::uint64_t offset = std::uint64_t(u32(data + 8)) + 16;
  return offset <= size && u32(data + offset - 4) == size - offset ? std::size_t(offset) : 0;
}

}  // namespace

const TexturePreview *PagePreviews::find(std::uint32_t size) const {
  for (const auto &entry : sizes) {
    if (entry.first == size) return &entry.second;
  }
  return nullptr;
}

std::uint64_t PagePreviews::bytes() const {
  std::uint64_t total = 0;
  for (const auto &entry : sizes) total += entry.second.rgba.size();
  return total;
}

void set_block_decoder(BlockDecoder decoder) { g_decoder.store(decoder, std::memory_order_release); }

bool has_block_decoder() { return g_decoder.load(std::memory_order_acquire) != nullptr; }

DecodedPixels decode_block_payload(const PageBytes &payload, const DecodedShape &shape) {
  const BlockDecoder decoder = g_decoder.load(std::memory_order_acquire);
  const std::size_t offset = data_offset(payload.data(), payload.size());
  return decoder != nullptr && offset != 0 ? decoder(shape, payload.data() + offset, payload.size() - offset)
                                           : DecodedPixels{};
}

std::size_t block_strip_bytes(std::int64_t block_format) {
  switch (block_format) {
    case 17: case 20: case 25: case 26: case 30:  // DXT1, RGTC_R, ETC, ETC2_R11, ETC2_RGB8
      return 8;
    case 18: case 19: case 21: case 22: case 23: case 24:  // DXT3, DXT5, RGTC_RG, BPTC_*
    case 28: case 31:                                      // ETC2_RG11, ETC2_RGBA8
      return 16;
    default:
      return 0;
  }
}

RowStrip decode_rows(const PayloadPtr &block, const DecodedShape &shape, std::uint32_t begin,
                     std::uint32_t end) {
  RowStrip out;
  const std::size_t block_bytes = block_strip_bytes(shape.block_format);
  const BlockDecoder decoder = g_decoder.load(std::memory_order_acquire);
  if (block == nullptr || decoder == nullptr || block_bytes == 0 || begin >= end ||
      end > shape.height || shape.width == 0) {
    return out;
  }
  const std::uint64_t row_bytes = (std::uint64_t(shape.width) + 3) / 4 * block_bytes;
  const std::uint64_t from = begin / 4 * row_bytes, to = (std::uint64_t(end) + 3) / 4 * row_bytes;
  const std::uint64_t total = block->identity_size();
  const IdentityFront front = identity_front(
      block, InflateSite::Preview, [&](const std::uint8_t *data, std::size_t ready) -> std::size_t {
        if (ready < 16) return 16;
        const std::uint64_t offset = std::uint64_t(u32(data + 8)) + 16;
        if (std::memcmp(data, kPayloadMagic, sizeof(kPayloadMagic)) != 0 || offset > total) return ready;
        return std::size_t(ready < offset ? offset : std::min(total, offset + to));
      });
  if (front.hold == nullptr) return out;
  const std::size_t offset = data_offset(front.data, front.size);
  if (offset == 0 || front.ready < offset + to) return out;
  DecodedShape strip = shape;
  strip.mipmaps = false;
  out.first = begin / 4 * 4;
  out.count = strip.height = std::min<std::uint32_t>(shape.height, (end + 3) / 4 * 4) - out.first;
  out.pixels = decoder(strip, front.data + offset + from, std::size_t(to - from));
  const std::int64_t expected = expected_data_bytes(shape.format, strip.width, strip.height, false);
  if (out.pixels.data == nullptr || expected < 0 || out.pixels.size != std::uint64_t(expected)) return {};
  return out;
}

void set_preview_page_sizes(std::uint64_t sizes) { g_page_sizes.store(sizes, std::memory_order_relaxed); }
std::uint64_t preview_page_sizes() { return g_page_sizes.load(std::memory_order_relaxed); }

std::shared_ptr<const PagePreviews> make_page_previews(const std::uint8_t *pixels, std::size_t size,
                                                       const DecodedShape &shape) {
  const std::uint64_t wanted = preview_page_sizes();
  if (wanted == 0 || !texture_preview_format_supported(shape.format)) return nullptr;
  auto out = std::make_shared<PagePreviews>();
  for (std::uint32_t n = 1; n <= 64; ++n) {
    if ((wanted >> (n - 1) & 1) == 0) continue;
    TexturePreview preview;
    if (!texture_preview(pixels, size, shape.format, shape.width, shape.height, n, std::nullopt, &preview)) {
      return nullptr;
    }
    out->sizes.emplace_back(n, std::move(preview));
  }
  return out;
}

void rest_payloads(PayloadCopy *copy, PayloadPtr *bytes, bool on_worker) {
  code_at_rest(&copy->block_bytes);
  if (*bytes != nullptr && copy->block_bytes != nullptr && copy->source_format >= 0) {
    auto from = std::make_shared<DecodedFrom>();
    from->shape = {copy->source_format, copy->format, static_cast<std::uint32_t>(copy->width),
                   static_cast<std::uint32_t>(copy->height), copy->mipmaps};
    from->block = copy->block_bytes;
    const std::size_t offset = data_offset((*bytes)->data(), (*bytes)->size());
    if (on_worker && offset != 0) {
      from->previews = make_page_previews((*bytes)->data() + offset, (*bytes)->size() - offset, from->shape);
    }
    if (on_worker && recipe_wanted(*copy)) {
      if (PayloadPtr recipe = make_recipe(copy, from->previews)) {
        *bytes = std::move(recipe);
        return;
      }
    }
    // The body was built by this copy and no other thread has it yet.
    const_cast<PayloadBytes &>(**bytes).decoded_from = std::move(from);
  }
  code_at_rest(bytes);
  *bytes = share_body(copy->hash, std::move(*bytes));
}

}  // namespace grc::rs

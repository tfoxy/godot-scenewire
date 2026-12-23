// Where a decoded texture payload came from, and the loading previews made while its pixels were
// at hand.
//
// A block-compressed texture has two payloads: the block bytes and the pixels the engine decoded
// from them. The decoded body carries a DecodedFrom, so a reader that wants a few rows of pixels
// decodes only those from the block body instead of inflating the decoded one.
//
// Engine-free: the engine's decoder is installed with set_block_decoder().
#ifndef GRC_RS_TEXTURE_SOURCE_H
#define GRC_RS_TEXTURE_SOURCE_H

#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

#include "rs_captured.h"
#include "rs_texture_preview.h"

namespace grc::rs {

struct PayloadCopy;

// An image's Image::Format values and shape on both sides of a decode.
struct DecodedShape {
  std::int64_t block_format = -1;
  std::int64_t format = -1;
  std::uint32_t width = 0, height = 0;
  bool mipmaps = false;
};

// Whole-image loading previews, one per requested size.
struct PagePreviews {
  std::vector<std::pair<std::uint32_t, TexturePreview>> sizes;
  const TexturePreview *find(std::uint32_t size) const;
  std::uint64_t bytes() const;
};

// PayloadBytes::decoded_from. Weak: the block body is a payload of its own, and a decoded body that
// also serves an unrelated texture with the same pixels must not keep it alive.
struct DecodedFrom {
  DecodedShape shape;
  std::weak_ptr<const PayloadBytes> block;
  std::shared_ptr<const PagePreviews> previews;  // null when none were made
};

// Decoded pixels and what keeps them alive; null `data` on failure.
struct DecodedPixels {
  std::shared_ptr<const void> hold;
  const std::uint8_t *data = nullptr;
  std::size_t size = 0;
};

// Decodes `size` data bytes of an image of `shape`. Called on worker threads, concurrently.
using BlockDecoder = DecodedPixels (*)(const DecodedShape &shape, const std::uint8_t *data,
                                       std::size_t size);
void set_block_decoder(BlockDecoder decoder);
bool has_block_decoder();
// The whole decode of an inflated block payload of `shape`.
DecodedPixels decode_block_payload(const PageBytes &payload, const DecodedShape &shape);

// Bytes of one 4x4 block when rows of blocks of this format can be decoded apart from the rest of
// the image and on any thread; otherwise 0. ASTC is left out: the engine's decoder setup for it is
// not thread safe.
std::size_t block_strip_bytes(std::int64_t block_format);

// Pixel rows [first, first + count) of level zero.
struct RowStrip {
  std::uint32_t first = 0, count = 0;
  DecodedPixels pixels;
};
// Decodes the block rows covering pixel rows [begin, end), reading only the front of the block
// body that holds them. Null pixels when it cannot: a format without strips, no decoder, a body
// that is not this shape's payload.
RowStrip decode_rows(const PayloadPtr &block, const DecodedShape &shape, std::uint32_t begin,
                     std::uint32_t end);

// The page sizes connected receivers want previews in, one bit per size (bit n - 1 for size n, at
// most 64). Zero while no receiver wants any, and then none are made. Any thread.
void set_preview_page_sizes(std::uint64_t sizes);
std::uint64_t preview_page_sizes();

// The previews of level zero at `pixels` in every wanted size; null when none are wanted or the
// format has no reader.
std::shared_ptr<const PagePreviews> make_page_previews(const std::uint8_t *pixels, std::size_t size,
                                                       const DecodedShape &shape);

// The last step of a texture copy: links a decoded payload to its block body and codes both at
// rest. `*bytes` is the copy's payload, not shared yet. A texture worker (`on_worker`) first makes the
// wanted page previews from the payload's pixels, and holds a decoded payload no receiver needs as a
// recipe (rs_payload_recipe.h). `*bytes` may then be a body another copy shares.
void rest_payloads(PayloadCopy *copy, PayloadPtr *bytes, bool on_worker);

}  // namespace grc::rs

#endif  // GRC_RS_TEXTURE_SOURCE_H

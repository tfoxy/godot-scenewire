// The host ASTC encoder wrapper over Arm's astcenc (third_party/astcenc).
//
// Straight RGBA8 mip levels in, ASTC 4x4 blocks out: LDR profile with a linear transfer and the
// "fastest" preset. Every level is the caller's. Block dimensions round up, so a level whose size
// is not a multiple of 4 ends in partial blocks. This header includes no astcenc header.
//
// A Codec owns one single-threaded astcenc context, built on first use and freed with the Codec.
// Use one Codec per job. Different Codecs may run concurrently, and the output does not depend on
// the thread or on earlier calls.
#ifndef GRC_RS_ASTC_ENCODE_H
#define GRC_RS_ASTC_ENCODE_H

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "rs_astc_reduce.h"
#include "rs_page_allocator.h"

namespace grc::rs::astc {

// The encoder a session declares, and the revision plus every setting that changes bytes. The
// second starts with the first and a '/'; it is a variant's `params` and part of its cache key.
inline constexpr const char *kEncoderName = "astcenc-5.3.0";
inline constexpr const char *kParamsId = "astcenc-5.3.0/4x4/ldr-linear/fastest";
// Those of an `astc4096` variant: the same encoder on the image rs_astc_reduce.h makes.
inline constexpr const char *kReducedParamsId = "astcenc-5.3.0/4x4/ldr-linear/fastest/max4096";
// Names how opacity() derives a proof. Part of the proof's cache key.
inline constexpr const char *kOpacityParamsId = "astcenc-5.3.0/astc4x4-linear/gom1/cell2";
// The same for reduced_opacity(). Textures of different sizes can share a reduced body and not its
// proof, so the key also needs the texture's size.
inline constexpr const char *kReducedOpacityParamsId = "astcenc-5.3.0/astc4x4-linear/gom1/cell2/max4096";

// width*height*4 bytes, row-major, straight (non-premultiplied) RGBA8.
struct Level {
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  const std::uint8_t *rgba = nullptr;
};

// ceil(width/4) * ceil(height/4) * 16.
constexpr std::size_t level_bytes(std::uint32_t width, std::uint32_t height) {
  return ((static_cast<std::size_t>(width) + 3) / 4) * ((static_cast<std::size_t>(height) + 3) / 4) * 16;
}

class Codec {
 public:
  Codec();
  ~Codec();
  Codec(const Codec &) = delete;
  Codec &operator=(const Codec &) = delete;

  // Appends every level's blocks to `out`, level 0 first. Level i must be
  // max(1, w0 >> i) x max(1, h0 >> i), with 1 to 32 levels. False with `error` set, and `out` as
  // it was, on a refusal or an encoder failure. Never throws.
  bool encode(const Level *levels, std::size_t count, PageBytes *out, std::string *error);

  // One level's blocks to straight RGBA8. False when `size` is not level_bytes() or decoding fails.
  bool decode_rgba8(const std::uint8_t *blocks, std::size_t size, std::uint32_t width,
                    std::uint32_t height, std::vector<std::uint8_t> *rgba);

  // The GOM1 proof of one level's alpha as an LDR decoder produces it at 16-bit float: exactly
  // 1.0 is opaque, exactly 0 is transparent, and every other value proves neither. Empty when
  // `size` is not level_bytes() or decoding fails.
  PageBytes opacity(const std::uint8_t *blocks, std::size_t size, std::uint32_t width,
                    std::uint32_t height);
  // The proof of a reduced image's blocks for the texture `full` it stands for.
  PageBytes reduced_opacity(const std::uint8_t *blocks, std::size_t size, Size reduced, Size full);

 private:
  // One level's alpha as opacity() reads it: 255 opaque, 0 transparent, 1 anything else.
  PageBytes alpha_classes(const std::uint8_t *blocks, std::size_t size, std::uint32_t width,
                          std::uint32_t height);
  struct Context;
  bool ready(std::string *error);
  std::unique_ptr<Context> context_;
};

}  // namespace grc::rs::astc

#endif  // GRC_RS_ASTC_ENCODE_H
